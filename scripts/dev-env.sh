#!/usr/bin/env bash
# source scripts/dev-env.sh: load explicit configuration and optional local tools.
LABCHAT_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
if [[ -f "$LABCHAT_ROOT/.env" ]]; then
    set -a
    source "$LABCHAT_ROOT/.env"
    set +a
fi
for LABCHAT_NODE in "$LABCHAT_ROOT"/.local-deps/node-*-linux-x64/bin; do
    if [[ -x "$LABCHAT_NODE/node" ]]; then export PATH="$LABCHAT_NODE:$PATH"; fi
done
if [[ -d "$LABCHAT_ROOT/.stage4-deps/usr/bin" ]]; then
    export PATH="$LABCHAT_ROOT/.stage4-deps/usr/bin:$PATH"
    export LD_LIBRARY_PATH="$LABCHAT_ROOT/.stage4-deps/usr/lib/x86_64-linux-gnu${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
fi
