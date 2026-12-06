#include <stdio.h>
#include <thread>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <errno.h>
#include <string.h>
#include <chrono>
#include <vector>
#include <sys/socket.h>
#include <arpa/inet.h>

#include "common.h"
#include "bluetoothHandler.h"
#include "bluetoothProfiles.h"

#include <google/protobuf/message_lite.h>
#include "proto/WifiStartRequest.pb.h"
#include "proto/WifiInfoResponse.pb.h"

static constexpr const char* INTERFACE_BLUEZ_PROFILE = "org.bluez.Profile1";


#pragma region BluezProfile
BluezProfile::BluezProfile(DBus::Path path): DBus::Object(path) {
    this->create_method<void(void)>(INTERFACE_BLUEZ_PROFILE, "Release", sigc::mem_fun(*this, &BluezProfile::Release));
    this->create_method<void(DBus::Path, std::shared_ptr<DBus::FileDescriptor>, DBus::Properties)>(INTERFACE_BLUEZ_PROFILE ,"NewConnection", sigc::mem_fun(*this, &BluezProfile::NewConnection));
    this->create_method<void(DBus::Path)>(INTERFACE_BLUEZ_PROFILE, "RequestDisconnection", sigc::mem_fun(*this, &BluezProfile::RequestDisconnection));
}
#pragma endregion BluezProfile


#pragma region AAWirelessLauncher
class AAWirelessLauncher {
public:
    AAWirelessLauncher(int fd): m_fd(fd) {};

    // Returns false if the phone stopped answering or hung up before the launch finished.
    bool launch() {
        // Non-blocking, so every read and write below is bounded by a deadline
        int fd_flags = fcntl(m_fd, F_GETFL);
        fcntl(m_fd, F_SETFL, fd_flags | O_NONBLOCK);

        WifiInfo wifiInfo = Config::instance()->getWifiInfo();

        Logger::instance()->info("Sending WifiStartRequest (ip: %s, port: %d)\n", wifiInfo.ipAddress.c_str(), wifiInfo.port);
        WifiStartRequest wifiStartRequest;
        wifiStartRequest.set_ip_address(wifiInfo.ipAddress);
        wifiStartRequest.set_port(wifiInfo.port);

        SendMessage(MessageId::WifiStartRequest, &wifiStartRequest);

        // The phone answers within a fraction of a second
        MessageId messageId = ReadMessage(std::chrono::steady_clock::now() + std::chrono::seconds(10), "waiting for WifiInfoRequest");

        if (messageId != MessageId::WifiInfoRequest) {
            Logger::instance()->info("Expected WifiInfoRequest, got %s (%d). Abort.\n", MessageName(messageId).c_str(), messageId);
            return false;
        }

        Logger::instance()->info("Sending WifiInfoResponse (ssid: %s, bssid: %s)\n", wifiInfo.ssid.c_str(), wifiInfo.bssid.c_str());
        WifiInfoResponse wifiInfoResponse;
        wifiInfoResponse.set_ssid(wifiInfo.ssid);
        wifiInfoResponse.set_key(wifiInfo.key);
        wifiInfoResponse.set_bssid(wifiInfo.bssid);
        wifiInfoResponse.set_security_mode(wifiInfo.securityMode);
        wifiInfoResponse.set_access_point_type(wifiInfo.accessPointType);

        SendMessage(MessageId::WifiInfoResponse, &wifiInfoResponse);

        // Then a WifiStartResponse and, once the phone has joined our Wi-Fi, a WifiConnectStatus.
        // Joining can take a while (about 15 s when the phone first has to leave a home network), but
        // Android Auto gives up on its own after roughly half a minute. If it gives up without telling us,
        // waiting forever would leave the phone stuck, so stop waiting after a while.
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(40);
        Logger::instance()->info("Waiting up to 40 s for the phone to join Wi-Fi\n");
        for (int i = 0; i < 2; i++) {
            messageId = ReadMessage(deadline, "waiting for the phone to join Wi-Fi");
            if (messageId == MessageId::Invalid) {
                return false;
            }
            if (messageId == MessageId::WifiConnectStatus) {
                break;
            }
        }
        return true;
    }

private:
    enum class MessageId {
        Invalid = -1,
        WifiStartRequest = 1,
        WifiInfoRequest = 2,
        WifiInfoResponse = 3,
        WifiVersionRequest = 4,
        WifiVersionResponse = 5,
        WifiConnectStatus = 6,
        WifiStartResponse = 7,
    };
    std::string MessageName(MessageId messageId) {
        switch (messageId) {
            case MessageId::WifiStartRequest:
                return "WifiStartRequest";
            case MessageId::WifiInfoRequest:
                return "WifiInfoRequest";
            case MessageId::WifiInfoResponse:
                return "WifiInfoResponse";
            case MessageId::WifiVersionRequest:
                return "WifiVersionRequest";
            case MessageId::WifiVersionResponse:
                return "WifiVersionResponse";
            case MessageId::WifiConnectStatus:
                return "WifiConnectStatus";
            case MessageId::WifiStartResponse:
                return "WifiStartResponse";
            default:
                return "UNKNOWN";
        }
    }

    void SendMessage(MessageId messageId, google::protobuf::MessageLite* message) {
        uint16_t messageSize = (uint16_t)message->ByteSizeLong();
        uint16_t length = messageSize + 4;

        unsigned char* buffer = new unsigned char[length];

        uint16_t networkShort = 0;
        networkShort = htons(messageSize);
        memcpy(buffer, &networkShort, sizeof(networkShort));

        networkShort = htons(static_cast<uint16_t>(messageId));
        memcpy(buffer + 2, &networkShort, sizeof(networkShort));

        message->SerializeToArray(buffer + 4, messageSize);

        bool ok = Transfer(true, buffer, length, std::chrono::steady_clock::now() + std::chrono::seconds(5), "sending");
        if (!ok) {
            Logger::instance()->info("Error sending %s, messageId: %d\n", MessageName(messageId).c_str(), messageId);
        }
        else {
            Logger::instance()->info("Sent %s, messageId: %d, wrote %d bytes\n", MessageName(messageId).c_str(), messageId, length);
        }

        delete[] buffer;
    }

    // Read or write exactly nbyte bytes on the non-blocking socket, giving up at the deadline.
    // Nothing here can block past the deadline.
    bool Transfer(bool write_, unsigned char* buf, size_t nbyte, std::chrono::steady_clock::time_point deadline, const char* what) {
        size_t done = 0;
        while (done < nbyte) {
            ssize_t n = write_ ? write(m_fd, buf + done, nbyte - done) : read(m_fd, buf + done, nbyte - done);
            if (n > 0) {
                done += n;
                continue;
            }
            if (n == 0 && !write_) {
                Logger::instance()->info("Phone closed the Bluetooth connection while %s\n", what);
                return false;
            }
            if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                Logger::instance()->info("Bluetooth error while %s: %s\n", what, strerror(errno));
                return false;
            }

            auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
            if (remaining <= 0) {
                Logger::instance()->info("Timed out over Bluetooth while %s\n", what);
                return false;
            }

            struct pollfd pfd = { m_fd, (short)(write_ ? POLLOUT : POLLIN), 0 };
            if (poll(&pfd, 1, (int)remaining) < 0 && errno != EINTR) {
                Logger::instance()->info("Bluetooth poll error while %s: %s\n", what, strerror(errno));
                return false;
            }
        }
        return true;
    }

    MessageId ReadMessage(std::chrono::steady_clock::time_point deadline, const char* what) {
        unsigned char header[4];
        if (!Transfer(false, header, sizeof(header), deadline, what)) {
            return MessageId::Invalid;
        }

        uint16_t length = (header[0] << 8) | header[1];
        MessageId messageId = static_cast<MessageId>((header[2] << 8) | header[3]);

        Logger::instance()->info("Read %s. length: %d, messageId: %d\n", MessageName(messageId).c_str(), length, messageId);

        if (length > 0) {
            std::vector<unsigned char> body(length);
            if (!Transfer(false, body.data(), length, deadline, "reading a message body")) {
                return MessageId::Invalid;
            }
        }

        return messageId;
    }

    int m_fd;
};
#pragma endregion AAWirelessLauncher

#pragma region AAWirelessProfile
void AAWirelessProfile::Release() {
    Logger::instance()->info("AA Wireless Release\n");
}

void AAWirelessProfile::NewConnection(DBus::Path path, std::shared_ptr<DBus::FileDescriptor> fd, DBus::Properties fdProperties) {
    Logger::instance()->info("AA Wireless NewConnection\n");
    Logger::instance()->info("Path: %s, fd: %d\n", path.c_str(), fd->descriptor());

    // Run the launch on its own thread and return right away. This handler runs on the D-Bus
    // dispatcher thread; blocking it here would also freeze the Bluetooth retry loop.
    // The thread keeps `fd` (and so the socket) alive until it is done.
    BluetoothHandler::instance().setLaunchInProgress(true);
    std::thread([fd]() {
        bool ok = AAWirelessLauncher(fd->descriptor()).launch();
        BluetoothHandler::instance().setLaunchInProgress(false);
        if (ok) {
            Logger::instance()->info("Bluetooth launch sequence completed\n");
            return;
        }

        // The phone gave up on this attempt. It won't try again while Bluetooth stays connected,
        // so reconnect Bluetooth to make Android Auto start over.
        Logger::instance()->info("Bluetooth launch sequence failed\n");
        shutdown(fd->descriptor(), SHUT_RDWR);
        BluetoothHandler::instance().requestReconnect();
    }).detach();
}

void AAWirelessProfile::RequestDisconnection(DBus::Path path) {
    Logger::instance()->info("AA Wireless RequestDisconnection\n");
    Logger::instance()->info("Path: %s\n", path.c_str());
}

AAWirelessProfile::AAWirelessProfile(DBus::Path path): BluezProfile(path) {};

/* static */ std::shared_ptr<AAWirelessProfile> AAWirelessProfile::create(DBus::Path path) {
    return std::shared_ptr<AAWirelessProfile>(new AAWirelessProfile(path));
}
#pragma endregion AAWirelessProfile

#pragma region HSPHSProfile
void HSPHSProfile::Release() {
    Logger::instance()->info("HSP HS Release\n");
}

void HSPHSProfile::NewConnection(DBus::Path path, std::shared_ptr<DBus::FileDescriptor> fd, DBus::Properties fdProperties) {
    Logger::instance()->info("HSP HS NewConnection\n");
    Logger::instance()->info("Path: %s, fd: %d\n", path.c_str(), fd->descriptor());
}

void HSPHSProfile::RequestDisconnection(DBus::Path path) {
    Logger::instance()->info("HSP HS RequestDisconnection\n");
    Logger::instance()->info("Path: %s\n", path.c_str());
}

HSPHSProfile::HSPHSProfile(DBus::Path path): BluezProfile(path) {};

/* static */ std::shared_ptr<HSPHSProfile> HSPHSProfile::create(DBus::Path path) {
    return std::shared_ptr<HSPHSProfile>(new HSPHSProfile(path));
}
#pragma endregion HSPHSProfile
