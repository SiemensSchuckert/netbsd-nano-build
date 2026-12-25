#!/bin/sh
# Load the module and point /dev/mem at it.  Run as root.
set -e
cd "$(dirname "$0")"

sysctl -n hw.modmem_major >/dev/null 2>&1 || modload ./modmem.kmod
major=$(sysctl -n hw.modmem_major)

[ -e /dev/mem.orig ] || mv /dev/mem /dev/mem.orig
rm -f /dev/mem
mknod /dev/mem c "$major" 0
chown root:kmem /dev/mem
chmod 600 /dev/mem
ls -l /dev/mem
