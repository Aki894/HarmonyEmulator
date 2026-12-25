#!/usr/bin/env bash
# Ensures caffeinate + PC VM are running, configures VNC password, wakes desktop,
# and opens the native macOS HarmonyDesktop.app window.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
APP="$ROOT/bin/HarmonyDesktop.app"
DASH="http://127.0.0.1:18555"
VNC_PASS="${HMOS7_VNC_PASSWORD:-hmos}"
GPU_MODE="${HMOS7_GPU:-2d}"
SHELL_PORT="${HMOS7_SHELL_PORT:-5556}"

if ! pgrep -x caffeinate >/dev/null 2>&1; then
    nohup caffeinate -i >/dev/null 2>&1 &
fi

HDC_TARGET=""
if [ "$GPU_MODE" = "venus" ]; then
    WIDTH="${HMOS7_WIDTH:-1408}"
    HEIGHT="${HMOS7_HEIGHT:-880}"
    if [ "${HMOS7_RES:-}" = "1664" ]; then
        WIDTH="${HMOS7_WIDTH:-1664}"
        HEIGHT="${HMOS7_HEIGHT:-1040}"
    fi
    if ! pgrep -f "qemu-venus/root/qemu/1.0.30/bin/qemu-system-aarch64" >/dev/null 2>&1; then
        echo "Starting HarmonyOS PC VM (Apple M5 Metal / Venus ${WIDTH}x${HEIGHT})..."
        rm -f "$ROOT/instances/pc/qmp.sock" "$ROOT/instances/pc/fb.shm"
        nohup env \
            HMOS7_GPU=venus \
            HMOS7_PROFILE=pc \
            HMOS7_INSTANCE=pc \
            HMOS7_DISPLAY=sdl \
            HMOS7_SHELL_PORT="$SHELL_PORT" \
            HMOS7_WIDTH="$WIDTH" \
            HMOS7_HEIGHT="$HEIGHT" \
            HMOS7_SMP="${HMOS7_SMP:-4}" \
            HMOS7_MEMORY="${HMOS7_MEMORY:-5120}" \
            bash "$ROOT/scripts/run-hmos7.sh" </dev/null >/tmp/qemu-venus-host.log 2>&1 &
        disown || true
        for _ in $(seq 1 40); do
            if [ -S "$ROOT/instances/pc/qmp.sock" ]; then
                break
            fi
            sleep 0.5
        done
    else
        echo "HarmonyOS PC VM (Apple M5 Metal / Venus) is already running."
    fi
    if [ ! -x "$APP/Contents/MacOS/HarmonyDesktop" ]; then
        bash "$ROOT/scripts/build-pc-tools.sh"
    fi
    echo "Launching HarmonyDesktop (Apple M5 Metal via fb.shm)..."
    HDC_PORT="${HMOS7_HDC_PORT:-5555}"
    nohup "$APP/Contents/MacOS/HarmonyDesktop" \
        --shm-fb "$ROOT/instances/pc/fb.shm" \
        --qmp-sock "$ROOT/instances/pc/qmp.sock" \
        --agent-sock "$ROOT/instances/pc/agent.sock" \
        --hdc-path "$ROOT/tools/hdc" \
        --hdc-target "127.0.0.1:${HDC_PORT}" </dev/null >/tmp/harmony-desktop.log 2>&1 &
    disown || true
    echo "HarmonyDesktop launched (log: /tmp/harmony-desktop.log, vm log: /tmp/qemu-venus-host.log)."
    exit 0
fi

# Check if PC instance is already running
HDC_TARGET="$(curl -sf "$DASH/api/status" | python3 -c '
import sys, json
d = json.load(sys.stdin)
for inst in d.get("running_instances", []):
    if inst.get("name") == "pc" and inst.get("pid", 0) > 0:
        print(inst.get("hdc_target", ""))
        break
' 2>/dev/null || true)"

if [ -z "$HDC_TARGET" ]; then
    echo "Starting HarmonyOS PC VM..."
    WIDTH=1920
    HEIGHT=1200
    if [ "${HMOS7_RES:-}" = "1664" ]; then
        HEIGHT=1248
    fi
    RESP="$(curl -sf -X POST "$DASH/api/instances/launch" \
        -H 'Content-Type: application/json' \
        -d "{\"profile\":\"pc\",\"instance\":\"pc\",\"display\":\"vnc\",\"width\":${WIDTH},\"height\":${HEIGHT},\"smp\":8}")"
    HDC_TARGET="$(printf '%s' "$RESP" | python3 -c 'import sys,json; print(json.load(sys.stdin).get("hdc_target",""))')"
fi

# Ensure VNC password is set via QMP
if [ -S "$ROOT/instances/pc/qmp.sock" ]; then
    python3 -c '
import socket, json, sys
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.connect(sys.argv[1])
s.recv(4096)
s.sendall(b"{\"execute\":\"qmp_capabilities\"}\n")
s.recv(4096)
s.sendall(json.dumps({"execute":"set_password","arguments":{"protocol":"vnc","password":sys.argv[2]}}).encode()+b"\n")
s.recv(4096)
s.close()
' "$ROOT/instances/pc/qmp.sock" "$VNC_PASS" >/dev/null 2>&1 || true
fi

# Wake, keep screen on, and ensure hmos-input-agent is running
if [ -n "$HDC_TARGET" ] && [ -x "$ROOT/tools/hdc" ]; then
    "$ROOT/tools/hdc" -t "$HDC_TARGET" shell "power-shell timeout -o 3600000; power-shell wakeup; pidof hmos-input-agent >/dev/null 2>&1 || setsid /system/bin/hmos-input-agent </dev/null >/data/local/tmp/hmos-agent.log 2>&1 &" >/dev/null 2>&1 || true
fi

if [ ! -x "$APP/Contents/MacOS/HarmonyDesktop" ]; then
    bash "$ROOT/scripts/build-pc-tools.sh"
fi

echo "Launching HarmonyDesktop (hdc=$HDC_TARGET)..."
DESKTOP_ARGS=(
    --host 127.0.0.1
    --port 5921
    --password "$VNC_PASS"
    --agent-sock "$ROOT/instances/pc/agent.sock"
    --hdc-path "$ROOT/tools/hdc"
)
if [ -n "$HDC_TARGET" ]; then
    DESKTOP_ARGS+=(--hdc-target "$HDC_TARGET")
fi
nohup "$APP/Contents/MacOS/HarmonyDesktop" "${DESKTOP_ARGS[@]}" </dev/null >/tmp/harmony-desktop.log 2>&1 &
disown
echo "HarmonyDesktop launched."
