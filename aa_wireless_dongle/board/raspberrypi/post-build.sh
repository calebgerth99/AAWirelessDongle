#!/bin/bash

set -u
set -e
set -x

mv ${TARGET_DIR}/etc/aawgd.conf ${BINARIES_DIR}/aawgd.conf
ln -sf /boot/aawgd.conf ${TARGET_DIR}/etc/aawgd.conf

# Mount point for the AALogs partition (rootfs is read-only at runtime)
mkdir -p ${TARGET_DIR}/logs

source board/raspberrypi/post-build.sh
