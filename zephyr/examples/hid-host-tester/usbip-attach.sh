#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
#
# Keep the native_sim tester attached to this Linux host over USB/IP.
# The tester leaves the bus for every testcase, which ends the USB/IP connection:
# attach it again whenever it is exported again. Run as root, stop with Ctrl+C.
#
# usage: usbip-attach.sh [server address] [bus ID]
set -u

server=${1:-127.0.0.1}
busid=${2:-1-1}

modprobe -a vhci-hcd usbhid || exit 1

# Ubuntu's /usr/bin/usbip only runs the tool built for the running kernel,
# fall back to any installed one, e.g. on WSL
usbip=usbip
if ! usbip version >/dev/null 2>&1; then
    for tool in /usr/lib/linux-tools/*/usbip /usr/lib/linux-tools-*/usbip; do
        if [ -x "${tool}" ] && "${tool}" version >/dev/null 2>&1; then
            usbip=${tool}
            break
        fi
    done
fi
if ! "${usbip}" version >/dev/null 2>&1; then
    echo "No working usbip tool found" >&2
    exit 1
fi

attached() {
    "${usbip}" port 2>/dev/null | grep -q -- "-> usbip://${server}:3240/${busid}\$"
}

# only try to attach an exported device, the server logs an error for every failed import
exported() {
    "${usbip}" list -r "${server}" 2>/dev/null | grep -q -- "^ *${busid}: "
}

trap 'echo; exit 0' INT TERM
echo "Attaching ${busid} from ${server} whenever it is exported"
while true; do
    if ! attached && exported && "${usbip}" attach -r "${server}" -b "${busid}" 2>/dev/null; then
        echo "$(date +%T.%3N) attached ${busid}"
    fi
    sleep 0.2
done
