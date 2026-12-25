#!/bin/sh
# Restore the original /dev/mem and unload the module.  Run as root.
set -e
[ -e /dev/mem.orig ] && mv -f /dev/mem.orig /dev/mem
modunload modmem
