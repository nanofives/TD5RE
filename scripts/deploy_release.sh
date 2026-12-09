#!/usr/bin/env bash
# deploy_release.sh - publish the TD5RE release to the LAN file server
# (mariano-server, the mini-server: x86_64 Intel N150 since 2026; it was a Raspberry Pi before,
# which is why the SSH key file is still named id_ed25519_rpi).
# Run from the dev machine (Git Bash). One-shot: manifest -> upload -> nginx -> firewall -> verify.
#
# Upload strategy (no rsync required):
#   * hash every file on the server, compare with the local manifest, tar ONLY what differs
#     (a first publish is the same path: everything differs), then upload the manifest last.
#     The diff uses python (always on the dev PCs), jq if python is missing. Before
#     2026-12-01 it needed jq, which MARIANO-PA does not have, so every publish there
#     fell through to the full 18k-file upload and called it a "first publish".
set -euo pipefail

# SERVER_HOST / SERVER_DIR: the old PI_HOST / PI_DIR names still work as overrides.
SERVER_HOST="${SERVER_HOST:-${PI_HOST:-mariano@mariano-server2.local}}"
SSH_KEY="${SSH_KEY:-$HOME/.ssh/id_ed25519_rpi}"
SERVER_DIR="${SERVER_DIR:-${PI_DIR:-/home/mariano/DockerApps}}"
REMOTE_DIR="${REMOTE_DIR:-/home/mariano/td5re-release}"
FILES_PORT="${TD5RE_FILES_PORT:-8088}"
LAN_CIDR="${LAN_CIDR:-192.168.0.0/16}"
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
DOCKERAPPS="${DOCKERAPPS:-$HOME/Desktop/Proyectos/DockerApps}"
SSH_OPTS="-o ConnectTimeout=15 -o BatchMode=yes -o StrictHostKeyChecking=accept-new"
SSH_CMD="ssh -i $SSH_KEY $SSH_OPTS"
# td5re.exe + td5re.ini.default: the DEV build, published so a LAN machine can run
# the affordances RELEASE compiles out (trace knobs, F12 overlay, selftest, control
# socket). The LIVE td5re.ini is deliberately NOT here — per-machine state.
META_FILES=(td5re_release.exe td5re_release.ini td5re_update.ps1 update.bat pending_to_test.csv td5re.exe td5re.ini.default THIRD_PARTY_NOTICES manifest.json)

# Pre-flight: confirm the server answers over SSH BEFORE the expensive manifest hash
# (SHA-256 over ~600 MB of re/assets). Exit 2 (distinct from a real failure) so
# callers — including /end Step 7e — can treat "server off" as a clean skip, not an error.
echo "[+] Pre-flight: checking $SERVER_HOST is reachable over SSH ..."
if ! $SSH_CMD "$SERVER_HOST" true 2>/dev/null; then
    echo "[!] $SERVER_HOST not reachable (SSH key: $SSH_KEY). Nothing was published."
    echo "    Re-run 'bash scripts/deploy_release.sh' when the server is online."
    exit 2
fi

echo "[+] (1/6) Regenerating manifest.json ..."
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "$(cygpath -w "$ROOT/scripts/make_release_manifest.ps1")"

echo "[+] (2/6) Ensuring remote release dir ..."
$SSH_CMD "$SERVER_HOST" "mkdir -p '$REMOTE_DIR/re/assets'"

echo "[+] (3/6) Uploading release files ..."
if command -v rsync >/dev/null 2>&1; then
    rsync -az --info=progress2 -e "$SSH_CMD" \
        "${META_FILES[@]/#/$ROOT/}" "$SERVER_HOST:$REMOTE_DIR/"
    rsync -az --delete --info=progress2 -e "$SSH_CMD" \
        "$ROOT/re/assets/" "$SERVER_HOST:$REMOTE_DIR/re/assets/"
else
    # The server is compared by the REAL sha256 of its files, not by its manifest.json.
    # 2026-12-02: an upload failed half-way (manifest paths use backslashes, and tar -T
    # reads a backslash as an escape, so files under re/assets could not be found), the manifest
    # still landed, and the next publish trusted it and said "nothing changed" while the
    # server kept serving the old exes. Hashing ~600 MB on the server takes a few seconds.
    tmp_remote="$(mktemp)"
    trap 'rm -f "$tmp_remote"' EXIT
    PY=""
    for c in python python3; do
        if command -v "$c" >/dev/null 2>&1 && "$c" -I -c "import json" >/dev/null 2>&1; then PY="$c"; break; fi
    done
    [ -n "$PY" ] || { echo "[!] python is needed for the incremental publish."; exit 1; }
    echo "    hashing the files on the server ..."
    $SSH_CMD "$SERVER_HOST" "cd '$REMOTE_DIR' && find . -type f ! -path './manifest*.json' -print0 | xargs -0 -r sha256sum" > "$tmp_remote"
    # The comparison runs to a file, not in a process substitution: a crash there must
    # stop the publish (set -e), never read as "nothing changed".
    tmp_changed="$(mktemp)"
    trap 'rm -f "$tmp_remote" "$tmp_changed"' EXIT
    "$PY" -I "$(cygpath -w "$ROOT/scripts/deploy_changed_files.py")" \
        "$(cygpath -w "$ROOT/manifest.json")" "$(cygpath -w "$tmp_remote")" > "$tmp_changed"
    mapfile -t CHANGED < <(tr -d '\r' < "$tmp_changed")
    if [ "${#CHANGED[@]}" -eq 0 ]; then
        echo "    every file on the server already matches."
    else
        echo "    ${#CHANGED[@]} file(s) differ on the server; uploading just those:"
        printf '        %s\n' "${CHANGED[@]:0:8}"
        [ "${#CHANGED[@]}" -gt 8 ] && echo "        ... and $(( ${#CHANGED[@]} - 8 )) more"
        tar -czf - -C "$ROOT" --verbatim-files-from -T "$tmp_changed" \
            | $SSH_CMD "$SERVER_HOST" "tar -xzf - -C '$REMOTE_DIR'"
    fi
    # The manifest goes LAST and only after the files arrived (set -e stops above on a failure),
    # so the server never advertises files it does not have.
    tar -czf - -C "$ROOT" manifest.json | $SSH_CMD "$SERVER_HOST" "tar -xzf - -C '$REMOTE_DIR'"
fi

echo "[+] (4/6) Syncing docker-compose.yml and starting the nginx host ..."
scp -i "$SSH_KEY" $SSH_OPTS "$DOCKERAPPS/docker-compose.yml" "$SERVER_HOST:$SERVER_DIR/docker-compose.yml"
$SSH_CMD "$SERVER_HOST" "cd '$SERVER_DIR' && docker compose up -d td5re-files"

echo "[+] (5/6) LAN firewall port $FILES_PORT ..."
# Ask for the rule only when the port does NOT answer from this PC: sudo on the server
# wants a password, so the old unconditional attempt printed a false warning on every publish.
LAN_URL="http://${SERVER_HOST#*@}:$FILES_PORT/manifest.json"
if curl -fsS -o /dev/null --max-time 8 "$LAN_URL" 2>/dev/null; then
    echo "    reachable from this PC ($LAN_URL): no firewall change needed."
elif $SSH_CMD "$SERVER_HOST" "sudo -n ufw allow from $LAN_CIDR to any port $FILES_PORT proto tcp comment 'td5re files LAN'" 2>/dev/null; then
    echo "    ufw rule added."
else
    echo "    [!] Port $FILES_PORT does not answer from this PC and the ufw rule could not be added"
    echo "        without a password. Run this once on the server:"
    echo "        sudo ufw allow from $LAN_CIDR to any port $FILES_PORT proto tcp comment 'td5re files LAN'"
fi

echo "[+] (6/6) Verifying ..."
$SSH_CMD "$SERVER_HOST" "curl -fsS http://localhost:$FILES_PORT/manifest.json >/dev/null && echo '    server OK - manifest reachable on the server'"

echo ""
echo "[+] Publish complete. On each game machine, run update.bat (or td5re_update.ps1)."
echo "    Files are served at: http://${SERVER_HOST#*@}:$FILES_PORT/"
