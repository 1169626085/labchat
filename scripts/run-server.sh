#!/usr/bin/env bash
set -euo pipefail
source "$(dirname "${BASH_SOURCE[0]}")/dev-env.sh"
cd "$LABCHAT_ROOT"
exec "$LABCHAT_ROOT/build/server/labchat" "${LABCHAT_SERVER_PORT:-9999}"
