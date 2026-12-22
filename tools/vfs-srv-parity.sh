#!/bin/bash
# Compatibility stub: vfs-srv parity tooling renamed to vfsd-parity.sh
# for the #476 S4 vfsd_live class; retired with userspace/vfs-srv.c in S5.
DIR="$(cd "$(dirname "$0")" && pwd)"
exec "$DIR/vfsd-parity.sh" "$@"
