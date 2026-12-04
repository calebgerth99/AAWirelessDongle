#!/bin/bash

set -e

# The AALogs partition needs at least one file for genimage to create it
cat > "${BINARIES_DIR}/README.txt" <<'EOF'
Logs from the Wireless Android Auto Dongle, saved every 10 seconds.

current.log - the most recent boot
boot-1.log  - the boot before that, boot-2.log the one before, and so on (up to 4)
EOF

source board/raspberrypi/post-image.sh
