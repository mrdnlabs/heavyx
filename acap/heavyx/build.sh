#!/bin/sh -eu

# Usage: ./build.sh [--cached]
# Builds HeavyX_<version>_aarch64.eap into this directory.
#
# Always a clean build unless --cached is given: BuildKit on WSL2 has served
# stale layers, which quietly packaged old source.
#
# To build a package that Axis will sign, put your signing identity in
# signing.env (not committed). Both values are shown on
# https://www.axis.com/support/acap-signing once you are signed in:
#   VENDOR=you@example.com
#   VENDOR_ID=0123456789

CRUNTIME=${CRUNTIME:-docker}     # e.g. CRUNTIME=podman
cd "$(dirname "$0")"

CACHE=--no-cache
[ "${1:-}" = '--cached' ] && CACHE=

VENDOR='' VENDOR_ID=''
[ -f signing.env ] && . ./signing.env
if [ -z "$VENDOR_ID" ]; then
	echo 'No signing.env: this package will work, but Axis will not sign it.'
fi

$CRUNTIME build --progress=plain $CACHE \
	--build-arg VENDOR="$VENDOR" --build-arg VENDOR_ID="$VENDOR_ID" -t heavyx-build .

EAP=$($CRUNTIME run --rm heavyx-build sh -c 'ls HeavyX_*.eap')
CONTAINER_ID=$($CRUNTIME create heavyx-build)
$CRUNTIME cp "$CONTAINER_ID:/opt/app/$EAP" .
$CRUNTIME rm "$CONTAINER_ID" >/dev/null
ls -l "$EAP"
