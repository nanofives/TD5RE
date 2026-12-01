#!/usr/bin/env bash
# deploy_release.sh - publish the TD5RE release to the LAN file server
# (mariano-server, the mini-server: x86_64 Intel N150 since 2026; it was a Raspberry Pi before,
# which is why the SSH key file is still named id_ed25519_rpi).
# Run from the dev machine (Git Bash). One-shot: manifest -> upload -> nginx -> firewall -> verify.
#
# Upload strategy (no rsync required):
#   * first publish        -> tar the whole release over SSH and extract on the server
#   * subsequent publishes -> diff local vs remote manifest and tar ONLY changed files.
#     The diff uses python (always on the dev PCs), jq if python is missing. Before
#     2026-12-01 it needed jq, which MARIANO-PA does not have, so every publish there
#     fell through to the full 18k-file upload and called it a "first publish".
set -euo pipefail

# SERVER_HOST / SERVER_DIR: the old PI_HOST / PI_DIR names still work as overrides.
SERVER_HOST="${SERVER_HOST:-${PI_HOST:-mariano@mariano-server.local}}"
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
META_FILES=(td5re_release.exe td5re_release.ini td5re_update.ps1 update.bat pending_to_test.csv td5re.exe td5re.ini.default manifest.json)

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
    tmp_remote="$(mktemp)"
    trap 'rm -f "$tmp_remote"' EXIT
    $SSH_CMD "$SERVER_HOST" "cat '$REMOTE_DIR/manifest.json' 2>/dev/null" > "$tmp_remote" || true
    PY=""
    for c in python python3; do
        if command -v "$c" >/dev/null 2>&1 && "$c" -I -c "import json" >/dev/null 2>&1; then PY="$c"; break; fi
    done
    if [ -s "$tmp_remote" ] && { [ -n "$PY" ] || command -v jq >/dev/null 2>&1; }; then
        echo "    incremental: diffing against the server manifest ..."
        if [ -n "$PY" ]; then
            # utf-8-sig: make_release_manifest.ps1 may write a BOM. tr -d '': Windows newlines.
            mapfile -t CHANGED < <("$PY" -I -c '
import json, sys
a = json.load(open(sys.argv[1], encoding="utf-8-sig"))
b = json.load(open(sys.argv[2], encoding="utf-8-sig"))
have = {f["path"]: f["sha256"] for f in b["files"]}
sys.stdout.reconfigure(encoding="utf-8")
for f in a["files"]:
    if have.get(f["path"]) != f["sha256"]:
        print(f["path"])
' "$(cygpath -w "$ROOT/manifest.json")" "$(cygpath -w "$tmp_remote")" | tr -d '')
        else
            # tr -d '': the Windows jq build emits CRLF; strip CR so paths stat cleanly.
            mapfile -t CHANGED < <(jq -r -n                 --slurpfile a "$ROOT/manifest.json"                 --slurpfile b "$tmp_remote" '
                  ($b[0].files | map({key: .path, value: .sha256}) | from_entries) as $bmap
                  | $a[0].files[] | select($bmap[.path] != .sha256) | .path' | tr -d '')
        fi
        if [ "${#CHANGED[@]}" -eq 0 ]; then
            echo "    nothing changed; refreshing manifest only."
            tar -czf - -C "$ROOT" manifest.json | $SSH_CMD "$SERVER_HOST" "tar -xzf - -C '$REMOTE_DIR'"
        else
            echo "    ${#CHANGED[@]} changed file(s); uploading just those."
            printf '%s\n' "${CHANGED[@]}" manifest.json \
                | tar -czf - -C "$ROOT" -T - \
                | $SSH_CMD "$SERVER_HOST" "tar -xzf - -C '$REMOTE_DIR'"
        fi
    else
        if [ -s "$tmp_remote" ]; then
            echo "    [!] the server has a manifest but neither python nor jq is here to diff it: full upload."
        else
            echo "    first publish (no manifest on the server): full upload via tar-over-ssh ..."
        fi
        tar -czf - -C "$ROOT" "${META_FILES[@]}" re/assets \
            | $SSH_CMD "$SERVER_HOST" "tar -xzf - -C '$REMOTE_DIR'"
    fi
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
