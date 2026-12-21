#!/usr/bin/env bash
# Deploy the CI-built MAO.dll (+ MAO.ini) FLAT into the Steam Deck's Skyrim SE
# install over SSH. The Deck runs a plain (non-MO2) install, so files drop
# straight into Data/SKSE/Plugins — no archive, no mod manager.
#
# Usage: tools/deploy_deck.sh [--run <id>] [--host <user@host>]
# Defaults: latest successful `native` run; host deck@marthdeck.
#
# The DLL only builds on Windows CI (MSVC ABI), so this pulls the artifact with
# gh, then scp's it to the Deck. MAO.ini is only copied if absent, so your
# on-Deck edits (hotkey/gamepad button) survive a redeploy — delete it there to
# reset. Prints the SKSE log path to tail after launching.
set -euo pipefail
cd "$(dirname "$0")/.."

RUN_ID=""
HOST="deck@marthdeck"
GAME="/home/deck/.local/share/Steam/steamapps/common/Skyrim Special Edition"
while [[ $# -gt 0 ]]; do
    case "$1" in
        --run)  RUN_ID="${2:?--run needs an id}"; shift 2 ;;
        --host) HOST="${2:?--host needs user@host}"; shift 2 ;;
        *) echo "unknown arg: $1" >&2; exit 1 ;;
    esac
done

PLUGINS="$GAME/Data/SKSE/Plugins"

if [[ -z "$RUN_ID" ]]; then
    RUN_ID=$(gh run list --workflow=native.yml --status success --limit 1 \
             --json databaseId -q '.[0].databaseId')
    [[ -n "$RUN_ID" ]] || { echo "ERROR: no successful 'native' run. Let CI go green first." >&2; exit 1; }
fi
echo "== MAO.dll from native run $RUN_ID -> $HOST =="

STAGE="$(mktemp -d)"
trap 'rm -rf "$STAGE"' EXIT
gh run download "$RUN_ID" -n MAO-dll -D "$STAGE"
[[ -f "$STAGE/MAO.dll" ]] || { echo "ERROR: artifact had no MAO.dll" >&2; exit 1; }
echo "DLL: $(stat -c '%s bytes' "$STAGE/MAO.dll")"

# Confirm the target exists before writing anything.
ssh -o BatchMode=yes "$HOST" "test -d '$PLUGINS'" \
    || { echo "ERROR: $PLUGINS not found on $HOST" >&2; exit 1; }

scp -q "$STAGE/MAO.dll" "$HOST:$PLUGINS/MAO.dll"
[[ -f "$STAGE/MAO.pdb" ]] && scp -q "$STAGE/MAO.pdb" "$HOST:$PLUGINS/MAO.pdb" || true

# Menu fonts (baked by the DLL at init; the skins expect them). Ship once.
ssh -o BatchMode=yes "$HOST" "mkdir -p '$PLUGINS/MAO/fonts'"
scp -q data/SKSE/Plugins/MAO/fonts/body.ttf data/SKSE/Plugins/MAO/fonts/head.ttf \
       data/SKSE/Plugins/MAO/fonts/sans.ttf "$HOST:$PLUGINS/MAO/fonts/"

# Regenerate the ESP + stamp the MCM version BEFORE anything below ships:
# the generator also writes the build-stamped Version control into
# data/MCM/Config/MAO/config.json, so the config scp must come after it.
python3 MAO_GenerateESP.py "$STAGE/esp" >/dev/null
[[ -f "$STAGE/esp/MAO.esp" ]] || { echo "ERROR: MAO_GenerateESP.py produced no MAO.esp" >&2; exit 1; }

# MCM Helper page definition (read-only; MCM Helper writes user choices to
# Data/MCM/Settings/MAO.ini, which the DLL reads last). Always refresh.
ssh -o BatchMode=yes "$HOST" "mkdir -p '$GAME/Data/MCM/Config/MAO'"
scp -q data/MCM/Config/MAO/config.json "$HOST:$GAME/Data/MCM/Config/MAO/config.json"
echo "MCM config deployed (version-stamped)"

# MCM registration script: SkyUI/MCM Helper only surface a page for a mod whose
# start-game quest carries an MCM_ConfigBase-derived script. MAO.esp ships that
# quest (MAO_MCMQuest -> MAO_MCM); the compiled script must be on disk.
if [[ -f data/Scripts/MAO_MCM.pex ]]; then
    ssh -o BatchMode=yes "$HOST" "mkdir -p '$GAME/Data/Scripts'"
    scp -q data/Scripts/MAO_MCM.pex "$HOST:$GAME/Data/Scripts/MAO_MCM.pex"
    echo "MCM script (MAO_MCM.pex) deployed"
else
    echo "WARNING: data/Scripts/MAO_MCM.pex missing — run tools/compile.sh MAO_MCM then re-copy (MCM won't register)"
fi

# MCM settings store (defaults). MCM Helper reads initial ModSetting values from
# here and writes user changes back. Seed it if absent; otherwise BACKFILL any
# keys added to the seed since the file was created (MCM Helper reads a key that
# is absent from an existing settings file as OFF/zero and won't fall back to
# config.json's defaultValue, so a new control looks dead until its key exists).
# The merge preserves the user's existing values — only missing keys are added.
SETTINGS="$GAME/Data/MCM/Settings/MAO.ini"
if ssh -o BatchMode=yes "$HOST" "test ! -f '$SETTINGS'"; then
    ssh -o BatchMode=yes "$HOST" "mkdir -p '$GAME/Data/MCM/Settings'"
    scp -q data/MCM/Settings/MAO.ini "$HOST:$SETTINGS"
    echo "seeded MCM Settings/MAO.ini (defaults)"
else
    scp -q "$HOST:$SETTINGS" "$STAGE/MAO.settings.ini"
    if python3 tools/merge_mcm_settings.py data/MCM/Settings/MAO.ini "$STAGE/MAO.settings.ini" \
       | grep -q "added"; then
        scp -q "$STAGE/MAO.settings.ini" "$HOST:$SETTINGS"
        echo "MCM Settings/MAO.ini on Deck — backfilled new keys (user values kept)"
    else
        echo "MCM Settings/MAO.ini already complete on Deck — left as-is"
    fi
fi

# Seed the INI only if the Deck doesn't already have one (preserve edits).
if ssh -o BatchMode=yes "$HOST" "test ! -f '$PLUGINS/MAO.ini'"; then
    scp -q data/SKSE/Plugins/MAO.ini "$HOST:$PLUGINS/MAO.ini"
    echo "seeded MAO.ini"
else
    echo "MAO.ini already on Deck — left as-is (delete it there to reset)"
fi

# ── ESP (P1a+): regenerate locally (pure Python, no CI), deploy flat into
# Data/, and enable it in the load order. The ESP is deterministic and never
# hand-edited, so it is always freshly generated here.
scp -q "$STAGE/esp/MAO.esp" "$HOST:$GAME/Data/MAO.esp"  # generated above, pre-config
echo "ESP: $(stat -c '%s bytes' "$STAGE/esp/MAO.esp")"

# Enable *MAO.esp in Plugins.txt if not already listed (flat install = manual
# load order). Located by find; the leading '*' marks it active.
ssh -o BatchMode=yes "$HOST" 'bash -s' <<'REMOTE'
P=$(find "$HOME/.local/share/Steam/steamapps/compatdata/489830" -iname 'plugins.txt' 2>/dev/null | head -1)
if [ -z "$P" ]; then echo "WARN: Plugins.txt not found — enable *MAO.esp manually"; exit 0; fi
if grep -qiE '^\*?MAO\.esp' "$P"; then
    echo "MAO.esp already in load order"
else
    printf '*MAO.esp\n' >> "$P"
    echo "enabled *MAO.esp in $(basename "$P")"
fi
REMOTE

echo "== deployed =="
ssh -o BatchMode=yes "$HOST" "ls -la '$PLUGINS/MAO.dll' '$PLUGINS/MAO.ini'"
echo
# The My Games subfolder is 'Skyrim.INI' (not 'Skyrim Special Edition') under
# Proton on this Deck (1.6.1130+ uses 'Skyrim Special Edition', leaving any old
# log behind), and can differ per setup — find the newest MAO.log by mtime.
LOGCMD="find /home/deck/.local/share/Steam/steamapps/compatdata -iname MAO.log -printf \"%T@ %p\\n\" 2>/dev/null | sort -rn | head -1 | cut -d\" \" -f2-"
echo "Launch Skyrim (via skse64_loader / Steam). Find + tail the log with:"
echo "  ssh $HOST 'tail -f \"\$($LOGCMD)\"'"
