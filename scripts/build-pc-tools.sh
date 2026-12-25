#!/usr/bin/env bash
# Builds all PC-profile native helpers:
#   1. egl_shim (libEGL_impl.so) -> fixes ArkWeb/Browser/Themes GPU process crash
#   2. hmos-input-agent          -> seamless 1:1 absolute mouse via virtio-serial
#   3. bin/HarmonyDesktop.app    -> native macOS Metal + AppKit VM window
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SDK="${HMOS7_SDK_NATIVE:-}"
sdk_available() {
    [ -x "$1/llvm/bin/clang" ] && [ -d "$1/sysroot/usr/include" ]
}
if [ -z "$SDK" ]; then
    for candidate in "$ROOT/.cache/clt/sdk/command-line-tools/sdk/default/openharmony/native" \
                     "$ROOT/.cache/ohos-sdk/native"; do
        if sdk_available "$candidate"; then
            SDK="$candidate"
            break
        fi
    done
elif ! sdk_available "$SDK"; then
    echo "ERROR: invalid HMOS7_SDK_NATIVE: $SDK (need clang and sysroot)" >&2
    exit 1
fi
APP="$ROOT/bin/HarmonyDesktop.app"

if [ -n "$SDK" ]; then
    echo "=== Building OHOS guest binaries with $SDK ==="
    mkdir -p "$ROOT/build/pc-out"
    "$SDK/llvm/bin/clang" --target=aarch64-linux-ohos --sysroot="$SDK/sysroot" \
        -O2 -fPIC -shared -fuse-ld=lld -Wl,-soname,libEGL.so.1 \
        "$ROOT/native/egl/egl_shim.c" -ldl \
        -o "$ROOT/build/pc-out/libEGL_impl.so"
    "$SDK/llvm/bin/clang" --target=aarch64-linux-ohos --sysroot="$SDK/sysroot" \
        -O2 -fPIE -pie -fuse-ld=lld -Wl,--export-dynamic \
        "$ROOT/native/guest/hmos_input_agent.c" -ldl \
        -o "$ROOT/build/pc-out/hmos-input-agent"
    chmod 0755 "$ROOT/build/pc-out/hmos-input-agent"
    "$SDK/llvm/bin/clang" --target=aarch64-linux-ohos --sysroot="$SDK/sysroot" \
        -O2 -fPIE -pie -fuse-ld=lld \
        "$ROOT/native/guest/hmos_clip.c" -ldl \
        -o "$ROOT/build/pc-out/hmos-clip"
    chmod 0755 "$ROOT/build/pc-out/hmos-clip"
else
    echo "WARN: OHOS SDK not found in .cache; skipping guest binaries" >&2
fi

echo "=== Building HarmonyDesktop.app (Swift + Metal + AppKit) ==="
mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources"
swiftc -O \
    -framework Cocoa -framework Metal -framework QuartzCore \
    "$ROOT/native/macos/HarmonyDesktop/AgentClient.swift" \
    "$ROOT/native/macos/HarmonyDesktop/RFBClient.swift" \
    "$ROOT/native/macos/HarmonyDesktop/ShmDisplayClient.swift" \
    "$ROOT/native/macos/HarmonyDesktop/MetalDisplayView.swift" \
    "$ROOT/native/macos/HarmonyDesktop/AppDelegate.swift" \
    "$ROOT/native/macos/HarmonyDesktop/main.swift" \
    -o "$APP/Contents/MacOS/HarmonyDesktop"

cat > "$APP/Contents/Info.plist" << 'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleExecutable</key><string>HarmonyDesktop</string>
    <key>CFBundleIdentifier</key><string>local.harmonyemulator.desktop</string>
    <key>CFBundleName</key><string>HarmonyDesktop</string>
    <key>CFBundlePackageType</key><string>APPL</string>
    <key>CFBundleShortVersionString</key><string>1.0</string>
    <key>CFBundleVersion</key><string>1</string>
    <key>LSMinimumSystemVersion</key><string>13.0</string>
    <key>NSHighResolutionCapable</key><true/>
</dict>
</plist>
EOF

chmod +x "$APP/Contents/MacOS/HarmonyDesktop"
echo "Done: $APP"

if [ -d /opt/homebrew/opt/libslirp ] && [ -f "$ROOT/native/macos/hmos_slirp_net.c" ]; then
    echo "=== Building hmos-slirp-net (zero-root NAT + hdc hostfwd) ==="
    mkdir -p "$ROOT/bin"
    clang -O2 -Wall -Wextra \
        -I/opt/homebrew/opt/libslirp/include \
        -L/opt/homebrew/opt/libslirp/lib \
        -Wl,-rpath,/opt/homebrew/opt/libslirp/lib \
        "$ROOT/native/macos/hmos_slirp_net.c" \
        -lslirp \
        -o "$ROOT/bin/hmos-slirp-net"
    chmod +x "$ROOT/bin/hmos-slirp-net"
    echo "Done: $ROOT/bin/hmos-slirp-net"
fi
