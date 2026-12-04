#include <stdio.h>
#include <unistd.h>
#include <signal.h>
#include <fcntl.h>
#include <string.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/poll.h>
#include <thread>
#include <optional>
#include <atomic>
#include <string>
#include <chrono>
#include <cstdint>

#include "common.h"
#include "usb.h"
#include "bluetoothHandler.h"
#include "proxyHandler.h"

void empty_signal_handler(int signal) {
    // Empty. We don't want to do anything but interrupt the thread.
}

// TCP socket of the session currently forwarding, or -1. Used by the SIGUSR2 handler.
static std::atomic<int> s_active_tcp_fd{-1};
static std::atomic<bool> s_wifi_disconnected{false};

static void wifi_disconnect_signal_handler(int signal) {
    // Sent by /usr/bin/aawg-wifi-event when hostapd reports the phone left the Wi-Fi network.
    // The TCP connection is dead then, so end the session now instead of waiting for the read timeout.
    // Only async-signal-safe calls here.
    int fd = s_active_tcp_fd.load();
    if (fd >= 0) {
        s_wifi_disconnected = true;
        shutdown(fd, SHUT_RDWR);
    }
}

/*static*/ void AAWProxy::installWifiDisconnectHandler() {
    struct sigaction sa;
    sa.sa_handler = wifi_disconnect_signal_handler;
    sigemptyset(&sa.sa_mask);
    // SA_RESTART: the signal also arrives when no session is active (e.g. Android briefly reconnecting
    // to the Wi-Fi during setup); blocking calls like accept() must carry on rather than fail with EINTR.
    sa.sa_flags = SA_RESTART;
    if (sigaction(SIGUSR2, &sa, NULL)) {
        Logger::instance()->info("Adding Wi-Fi disconnect signal handler failed: %s\n", strerror(errno));
    }
}

ssize_t AAWProxy::readFully(int fd, unsigned char *buffer, size_t nbyte) {
    size_t remaining_bytes = nbyte;
    while (remaining_bytes > 0) {
        ssize_t len = read(fd, buffer, remaining_bytes);

        if (len <= 0) {
            // Error, cannot read more.
            return len;
        }

        buffer += len;
        remaining_bytes -= len;
    }

    return nbyte;
}

ssize_t AAWProxy::readMessage(int fd, unsigned char *buffer, size_t buffer_len) {
    size_t header_length = 4;
    if (ssize_t len = readFully(fd, buffer, header_length); len <= 0) {
        return len;
    }

    size_t message_length = (buffer[2] << 8) + buffer[3];

    constexpr char FRAME_TYPE_FIRST = 1 << 0;
    constexpr char FRAME_TYPE_LAST = 1 << 1;
    constexpr char FRAME_TYPE_MASK = FRAME_TYPE_FIRST | FRAME_TYPE_LAST;
    if ((buffer[1] & FRAME_TYPE_MASK) == FRAME_TYPE_FIRST) { // This means the header is 8 bytes long, we need to read four more bytes.
        message_length += 4;
    }

    if ((header_length + message_length) > buffer_len) {
        // Not enough space in the buffer. This is unexpected.
        errno = EMSGSIZE;
        return -1;
    }

    if (ssize_t len = readFully(fd, buffer + header_length, message_length); len <= 0) {
        return len;
    }

    return header_length + message_length;
}

static const char* controlMessageName(uint16_t type) {
    switch (type) {
        case 0x0001: return "VERSION_REQUEST";
        case 0x0002: return "VERSION_RESPONSE";
        case 0x0003: return "SSL_HANDSHAKE";
        case 0x0004: return "AUTH_COMPLETE";
        case 0x0005: return "SERVICE_DISCOVERY_REQUEST";
        case 0x0006: return "SERVICE_DISCOVERY_RESPONSE";
        case 0x0007: return "CHANNEL_OPEN_REQUEST";
        case 0x0008: return "CHANNEL_OPEN_RESPONSE";
        case 0x000b: return "PING_REQUEST";
        case 0x000c: return "PING_RESPONSE";
        case 0x000f: return "BYEBYE_REQUEST";
        case 0x0010: return "BYEBYE_RESPONSE";
        default: return "";
    }
}

void AAWProxy::logMessage(const std::string& from, const unsigned char *buffer, ssize_t len, int index) {
    if (len < 4) {
        Logger::instance()->info("%s msg #%d: %zd bytes\n", from.c_str(), index, len);
        return;
    }

    // Android Auto frame header: channel, flags, 2 byte length, (4 byte total length on first of multiple frames)
    constexpr unsigned char FRAME_TYPE_FIRST = 1 << 0;
    constexpr unsigned char FRAME_TYPE_LAST = 1 << 1;
    constexpr unsigned char FRAME_ENCRYPTED = 1 << 3;

    unsigned char channel = buffer[0];
    unsigned char flags = buffer[1];
    size_t header_length = ((flags & (FRAME_TYPE_FIRST | FRAME_TYPE_LAST)) == FRAME_TYPE_FIRST) ? 8 : 4;

    if (!(flags & FRAME_ENCRYPTED) && (flags & FRAME_TYPE_FIRST) && (size_t)len >= header_length + 2) {
        uint16_t type = (buffer[header_length] << 8) | buffer[header_length + 1];
        Logger::instance()->info("%s msg #%d: %zd bytes, channel %u, flags 0x%02x, type 0x%04x %s\n",
            from.c_str(), index, len, channel, flags, type, channel == 0 ? controlMessageName(type) : "");
    } else {
        Logger::instance()->info("%s msg #%d: %zd bytes, channel %u, flags 0x%02x%s\n",
            from.c_str(), index, len, channel, flags, (flags & FRAME_ENCRYPTED) ? " (encrypted)" : "");
    }
}

void AAWProxy::forward(ProxyDirection direction, std::atomic<bool>& should_exit) {
    using Clock = std::chrono::steady_clock;
    constexpr int LOG_FIRST_MESSAGES = 25;
    constexpr auto STALL_THRESHOLD = std::chrono::milliseconds(1000);
    constexpr auto STATS_INTERVAL = std::chrono::seconds(60);

    int message_count = 0;
    unsigned long long total_bytes = 0;
    size_t bytes_since_stats = 0;
    const auto start_time = Clock::now();
    auto last_read_time = start_time;
    auto last_stats_time = start_time;

    size_t buffer_len = 16384;
    unsigned char buffer[buffer_len];

    bool read_message;
    int read_fd, write_fd;
    std::string read_name, write_name;
    switch (direction) {
        case ProxyDirection::TCP_to_USB:
            read_message = true;

            read_fd = m_tcp_fd;
            read_name = "TCP";

            write_fd = m_usb_fd;
            write_name = "USB";
            break;
        case ProxyDirection::USB_to_TCP:
            read_message = false;

            read_fd = m_usb_fd;
            read_name = "USB";

            write_fd = m_tcp_fd;
            write_name = "TCP";
            break;
    }

    while (!should_exit) {
        // Read
        ssize_t len = read_message ? readMessage(read_fd, buffer, buffer_len) : read(read_fd, buffer, buffer_len);

        if (len <= 0) {
            // Start logging read/write details if there is an error.
            m_log_communication = true;
        }
        if (m_log_communication) {
            Logger::instance()->info("%d bytes read from %s\n", len, read_name.c_str());
        }

        if (len < 0) {
            Logger::instance()->info("Read from %s failed: %s\n", read_name.c_str(), strerror(errno));
            break;
        }
        else if (len == 0) {
            if (s_wifi_disconnected) {
                Logger::instance()->info("Phone left the Wi-Fi network, ending the session\n");
            }
            break;
        }
        else if (should_exit) {
            break;
        }

        // Diagnostics: log the start of the session, gaps in the data (stutters) and periodic throughput
        auto now = Clock::now();
        auto gap = std::chrono::duration_cast<std::chrono::milliseconds>(now - last_read_time);
        if (message_count > 0 && gap >= STALL_THRESHOLD) {
            Logger::instance()->info("%s -> %s: no data for %lld ms\n", read_name.c_str(), write_name.c_str(), (long long)gap.count());
        }
        last_read_time = now;

        message_count++;
        total_bytes += len;
        bytes_since_stats += len;

        if (message_count <= LOG_FIRST_MESSAGES) {
            logMessage(read_name, buffer, len, message_count);
        }

        if (now - last_stats_time >= STATS_INTERVAL) {
            auto interval = std::chrono::duration_cast<std::chrono::seconds>(now - last_stats_time);
            Logger::instance()->info("%s -> %s: %zu KB in last %lld s\n", read_name.c_str(), write_name.c_str(), bytes_since_stats / 1024, (long long)interval.count());
            bytes_since_stats = 0;
            last_stats_time = now;
        }

        // Write
        ssize_t wlen = write(write_fd, buffer, len);

        if (wlen <= 0) {
            // Start logging read/write details if there is an error.
            m_log_communication = true;
        }
        if (m_log_communication) {
            Logger::instance()->info("%d bytes written to %s\n", wlen, write_name.c_str());
        }

        if (wlen < 0) {
            Logger::instance()->info("Write to %s failed: %s\n", write_name.c_str(), strerror(errno));
            break;
        }
        else if (should_exit) {
            break;
        }
    }

    auto duration = std::chrono::duration_cast<std::chrono::seconds>(Clock::now() - start_time);
    Logger::instance()->info("%s -> %s ended after %lld s, %d reads, %llu KB\n",
        read_name.c_str(), write_name.c_str(), (long long)duration.count(), message_count, total_bytes / 1024);

    stopForwarding(should_exit);
}

void AAWProxy::stopForwarding(std::atomic<bool>& should_exit) {
    Logger::instance()->info("Interrupting threads to stop forwarding\n");
    should_exit = true;

    if (m_usb_tcp_thread) {
        pthread_kill(m_usb_tcp_thread->native_handle(), SIGUSR1);
    }

    if (m_tcp_usb_thread) {
        pthread_kill(m_tcp_usb_thread->native_handle(), SIGUSR1);
    }
}

void AAWProxy::handleClient(int server_sock) {
    struct sockaddr client_address;
    socklen_t client_addresslen = sizeof(client_address);
    if ((m_tcp_fd = accept(server_sock, &client_address, &client_addresslen)) < 0) {
        close(server_sock);
        Logger::instance()->info("accept failed: %s\n", strerror(errno));
        return;
    }

    close(server_sock);

    Logger::instance()->info("Tcp server accepted connection\n");

    // Phone connected via TCP, we can stop retrying bluetooth connection
    BluetoothHandler::instance().stopConnectWithRetry();

    if (Config::instance()->getConnectionStrategy() != ConnectionStrategy::USB_FIRST) {
        // A responsive headunit asks for accessory mode within about a second, so don't wait too long
        // before giving up and retrying the whole connection.
        if (!UsbManager::instance().enableDefaultAndWaitForAccessory(std::chrono::seconds(15))) {
            close(m_tcp_fd);
            m_tcp_fd = -1;
            return;
        }
    }

    Logger::instance()->info("Opening usb accessory\n");
    if ((m_usb_fd = open("/dev/usb_accessory", O_RDWR)) < 0) {
        Logger::instance()->info("error opening /dev/usb_accessory: %s\n", strerror(errno));
        close(m_tcp_fd);
        m_tcp_fd = -1;
        return;
    }

    // Set timeout on the TCP socket
    struct timeval tv = {
        .tv_sec = 10,
        .tv_usec = 0,
    };

    if (setsockopt(m_tcp_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv))) {
        Logger::instance()->info("setsockopt failed: %s\n", strerror(errno));
        return;
    }

    // Setup signal handler
    struct sigaction sa;
    sa.sa_handler = empty_signal_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    if (sigaction(SIGUSR1, &sa, NULL)) {
        Logger::instance()->info("Adding signal handler failed: %s\n", strerror(errno));
    }

    Logger::instance()->info("Forwarding data between TCP and USB\n");
    s_wifi_disconnected = false;
    s_active_tcp_fd = m_tcp_fd;
    std::atomic<bool> should_exit = false;
    m_usb_tcp_thread = std::thread(&AAWProxy::forward, this, ProxyDirection::USB_to_TCP, std::ref(should_exit));
    m_tcp_usb_thread = std::thread(&AAWProxy::forward, this, ProxyDirection::TCP_to_USB, std::ref(should_exit));

    m_usb_tcp_thread->join();
    m_usb_tcp_thread = std::nullopt;

    m_tcp_usb_thread->join();
    m_tcp_usb_thread = std::nullopt;

    // Stop the Wi-Fi disconnect handler from touching the socket before it is closed
    s_active_tcp_fd = -1;

    signal(SIGUSR1, SIG_DFL);

    close(m_usb_fd);
    m_usb_fd = -1;

    close(m_tcp_fd);
    m_tcp_fd = -1;

    Logger::instance()->info("Forwarding stopped\n");
}

std::optional<std::thread> AAWProxy::startServer(int32_t port) {
    Logger::instance()->info("Starting tcp server\n");
    int server_sock;
    if ((server_sock = socket(AF_INET, SOCK_STREAM, 0)) < 0) {
        Logger::instance()->info("creating socket failed: %s\n", strerror(errno));
        return std::nullopt;
    }

    int opt = 1;
    if (setsockopt(server_sock, SOL_SOCKET, SO_REUSEADDR | SO_REUSEPORT, &opt, sizeof(opt))) {
        Logger::instance()->info("setsockopt failed: %s\n", strerror(errno));
        return std::nullopt;
    }

    struct sockaddr_in address;
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = INADDR_ANY;
    address.sin_port = htons(port);

    if (bind(server_sock, (struct sockaddr*)&address, sizeof(address)) < 0) {
        Logger::instance()->info("bind failed: %s\n", strerror(errno));
        return std::nullopt;
    }

    if (listen(server_sock, 3) < 0) {
        Logger::instance()->info("listen failed: %s\n", strerror(errno));
        return std::nullopt;
    }

    Logger::instance()->info("Tcp server listening on %d\n", port);

    return std::thread(&AAWProxy::handleClient, this, server_sock);
}
