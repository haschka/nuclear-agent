#!/bin/sh
# generate ./configure (needs autoconf, automake and pkg-config/pkgconf)
set -e
cd "$(dirname "$0")"
mkdir -p m4
autoreconf --install --force --warnings=all
echo "now: ./configure && make"
