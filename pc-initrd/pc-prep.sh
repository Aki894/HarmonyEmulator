#!/bin/sh
# PC profile variant of /qoverlay/boot/prep.sh.
# Difference: does NOT bind the phone overlay's oobe / hw_defaults.para /
# display_manager_config.xml over the PC donor files, so the guest keeps
# const.product.devicetype=2in1 (HUAWEI MateBook Pro) and 2in1-only HAPs
# such as com.ohos.sceneboard (module pc_sceneboard) pass the syscap /
# device-type check in bm install.
R=${1:-/hmos-root}
Q=/qoverlay
echo "prep: PC setup on $R"

# 1. Overlay /vendor (our composer/buffer VDIs, SwiftShader Vulkan ICD, Mesa GLES, HUKS, UserIAM, vendor params)
mount -t overlay -o lowerdir=$Q/vendor:/hmos/vendor overlay "$R/vendor" || echo "prep: WARN vendor overlay failed"
# Re-hide donor vendor/etc/init so Kirin vendor services never launch
[ -d "$R/vendor/etc/init" ] && mount -t tmpfs -o mode=0755,size=4m hmos-init "$R/vendor/etc/init"

# 2. Copy our /system overlay files (patched donor libs, shims, render_service_launcher, useriam.json, swrast)
cp -a "$Q/system/." "$R/system/"

# 2b. Install PC donor libraries patched by build/build-overlay-pc.sh (they must win over the phone copies
#     above): libaccountmgr TEE stub (no 115s block on SA 8001), libcode_sign_utils fs-verity skip,
#     libkey_enable EnableKeyInProfileByRust stub, platformsdk/libaudio_policy_client CheckSystemAbility.
if [ -d /pc-libs ]; then
    ( cd /pc-libs && find system -type f ) | while read -r f; do
        mkdir -p "$R/$(dirname "$f")"
        cp -f "/pc-libs/$f" "$R/$f" || echo "prep: WARN copy $f failed"
        chmod 0644 "$R/$f" 2>/dev/null || true
    done
    echo "prep: installed $(cd /pc-libs && find system -type f | wc -l) patched PC libs"
fi

# 2c. Phone-donor vendor libraries that the QEMU Vulkan ICD wrapper was built against. The MateBook
#     libgralloc_priv.z.so misses gralloc::GrallocAttrBufferMgr::AllocAttrBuffer, which makes the loader
#     drop vulkan.hvgr_v210.so and vkCreateInstance fail (render_service then crashes on a null surface).
#     $R/vendor is an overlay without a writable upper, so bind the phone lib over the donor path.
if [ -d /pc-libs/vendor ]; then
    ( cd /pc-libs/vendor && find . -type f ) | while read -r f; do
        t="$R/vendor/${f#./}"
        [ -e "$t" ] || { mkdir -p "$(dirname "$t")"; cp -f "/pc-libs/vendor/$f" "$t" 2>/dev/null; }
        mount --bind "/pc-libs/vendor/$f" "$t" || echo "prep: WARN bind vendor/${f#./} failed"
    done
    echo "prep: overlaid $(cd /pc-libs/vendor && find . -type f | wc -l) phone vendor lib(s)"
fi

# 2d. sys_prod file overrides (bind over read-only donor files): flat pointer-acceleration curves
if [ -d /pc-libs/sys_prod ]; then
    ( cd /pc-libs/sys_prod && find . -type f ) | while read -r f; do
        t="$R/sys_prod/${f#./}"
        mount --bind "/pc-libs/sys_prod/$f" "$t" || echo "prep: WARN bind sys_prod/${f#./} failed"
    done
    echo "prep: overlaid $(cd /pc-libs/sys_prod && find . -type f | wc -l) sys_prod file(s)"
fi

# 3. Bind configs over donor read-only partitions
b() { mount --bind "$Q/etc/$1" "$R/$2" || echo "prep: WARN bind $1 -> $2 failed"; }
b distributed_file.para system/etc/param/distributed_file.para
b security/trusted_root_ca.json system/etc/security/trusted_root_ca.json
b security/trusted_apps_sources.json system/etc/security/trusted_apps_sources.json

# 3b. PC hdf_devhost service set: the phone overlay cfg uses hostId 8/9 for composer/allocator, but the
#     MateBook chip_prod hcb assigns composer_host=9 and allocator_host=10 (host 9's devices would be
#     grabbed by the allocator process, leaving allocator_service unregistered and the screen black).
if [ -f /pc-init/hdf_devhost.cfg ]; then
    cp -f /pc-init/hdf_devhost.cfg "$R/system/etc/init/hdf_devhost.cfg" && \
        echo "prep: installed PC hdf_devhost.cfg (composer_host=9, allocator_host=10)"
fi

# 3d. Skip OOBE: HwStartupGuide deadlocks offline (device_activate_service waits for WaitOobeReady),
#     so hide the wizard and pre-set init.sceneboard.finish, which also fires the overlay's
#     qemu-sceneboard-up job (qemu_display_wake + qemu_keep_awake) so the panel stays awake.
if [ -f /pc-init/qemu_pc_skip.cfg ]; then
    cp -f /pc-init/qemu_pc_skip.cfg "$R/system/etc/init/qemu_pc_skip.cfg" && \
        echo "prep: installed qemu_pc_skip.cfg (init.sceneboard.finish=true)"
fi
if [ -f /pc-init/hmos_input_agent.cfg ]; then
    cp -f /pc-init/hmos_input_agent.cfg "$R/system/etc/init/hmos_input_agent.cfg" && \
        echo "prep: installed hmos_input_agent.cfg (virtio-serial seamless mouse)"
fi
if [ -f "$R/system/bin/hmos-input-agent" ]; then
    chmod 0755 "$R/system/bin/hmos-input-agent"
fi
if [ -f "$R/system/bin/hmos-clip" ]; then
    chmod 0755 "$R/system/bin/hmos-clip"
fi
for d in "$R/system/app/HwStartupGuide" \
         "$R/data/app/el1/bundle/public/com.huawei.hmos.hwstartupguide"; do
    if [ -d "$d" ]; then
        mount -t tmpfs -o mode=0755,size=1m hmos-skip "$d" && echo "prep: hid $(basename "$d")"
    fi
done

# 3e. PC-derived params: keep devicetype=2in1, disable Nearlink and HDR (no Kirin NPAPI/HDR in QEMU),
#     and 220 dpi for the 1920x1200 (16:10) desktop.
if [ -f "$R/sys_prod/media/themes/Boundless.hwt" ]; then
    : > /hmos-ram/empty.hwt
    mount --bind /hmos-ram/empty.hwt "$R/sys_prod/media/themes/Boundless.hwt" && \
        echo "prep: disabled Boundless.hwt live video wallpaper (fallback to static JPEG)"
fi
if [ -f "$R/sys_prod/etc/param/hw_defaults.para" ]; then
    sed -e 's/^const.nearlink.enable=true$/const.nearlink.enable=false/' \
        -e 's/^const.display.hdr_picture_support=true$/const.display.hdr_picture_support=false/' \
        -e 's/^const.display.support_aihdr_picture=true$/const.display.support_aihdr_picture=false/' \
        -e 's/^const.display.aihdr_picture_default_enable=true$/const.display.aihdr_picture_default_enable=false/' \
        "$R/sys_prod/etc/param/hw_defaults.para" > /hmos-ram/hw_defaults.para
    mount --bind /hmos-ram/hw_defaults.para "$R/sys_prod/etc/param/hw_defaults.para" || \
        echo "prep: WARN hw_defaults.para bind failed"
fi
if [ -f "$R/sys_prod/etc/window/resources/display_manager_config.xml" ]; then
    sed 's|<dpi>[0-9]*</dpi>|<dpi>220</dpi>|' \
        "$R/sys_prod/etc/window/resources/display_manager_config.xml" > /hmos-ram/display_manager_config.xml
    mount --bind /hmos-ram/display_manager_config.xml "$R/sys_prod/etc/window/resources/display_manager_config.xml" || \
        echo "prep: WARN display_manager_config bind failed"
fi

# 4. Device nodes & cgroups required by render_service / allocator_host / composer_host / multimodalinput
mkdir -p "$R/dev/memcg/perf_critical" "$R/dev/memcg/perf_sensitive" 2>/dev/null || true
chmod 0666 "$R/dev/dri/card0" 2>/dev/null || true
chmod 0666 "$R/dev/dri/renderD128" 2>/dev/null || true
chmod 0666 "$R/dev/dma_heap/system" 2>/dev/null || true
for ev in "$R"/dev/input/event*; do [ -c "$ev" ] && chmod 0666 "$ev" 2>/dev/null || true; done

# 5. Pre-create writable log files & per-UID dbkeys dirs for libdbkeys.so
mkdir -p "$R/data/local/tmp" "$R/data/log/hilog" "$R/data/samgr" \
         "$R/data/service/el1/public/hdc" "$R/data/service/el1/public/database/.sheng-dbkeys" \
         "$R/data/data/huks_service" "$R/storage/media"
chmod 0777 "$R/data/local/tmp"
chmod 0711 "$R/storage/media" "$R/data/service/el1/public/database/.sheng-dbkeys"
for f in render-stderr.log render-mesa.log sheng-composer-metrics.txt; do
    : > "$R/data/local/tmp/$f"
    chmod 0666 "$R/data/local/tmp/$f"
done

while IFS=: read -r name pass uid gid rest; do
    case "$uid" in ""|*[!0-9]*) continue;; esac
    [ "$uid" -lt 10000 ] || continue
    mkdir -p "$R/data/service/el1/public/database/.sheng-dbkeys/$uid"
    chown "$uid:$gid" "$R/data/service/el1/public/database/.sheng-dbkeys/$uid" 2>/dev/null || true
    chmod 0700 "$R/data/service/el1/public/database/.sheng-dbkeys/$uid"
done < "$R/system/etc/passwd"

# 3f. Read-only bind-mount real preset JPEGs over Huawei's broken 10-byte-trailed ASTC wallpaper cache.
#     Kernel bind,ro cannot be bypassed by root/CAP_DAC_OVERRIDE or permissive SELinux, and a tiny
#     1s watcher on /hmos-root/data re-binds any slot if wallpaper_service updates *.jpg live.
T_DIR="$R/data/service/el1/public/themes/100"
for kind in "home:home_wallpaper_0.jpg" "lock:unlock_wallpaper_0.jpg"; do
    sub="${kind%%:*}"
    fn="${kind#*:}"
    fa="$T_DIR/a/system/${sub}/base/resources/${fn}"
    fb="$T_DIR/b/system/${sub}/base/resources/${fn}"
    if [ ! -f "$fa" ] && [ -f "$fb" ]; then
        mkdir -p "$(dirname "$fa")"
        cp -p "$fb" "$fa" 2>/dev/null || cp "$fb" "$fa"
    elif [ ! -f "$fb" ] && [ -f "$fa" ]; then
        mkdir -p "$(dirname "$fb")"
        cp -p "$fa" "$fb" 2>/dev/null || cp "$fa" "$fb"
    fi
done
for pair in "A:a" "B:b"; do
    SLOT="${pair%%:*}"
    slot="${pair#*:}"
    if [ -d "$T_DIR/${slot}/system/long_take" ]; then
        rm -rf "$T_DIR/${slot}/system/long_take" && echo "prep: removed ${slot}/system/long_take (prevents black VideoDecoderXComponentSurface)"
    fi
    for kind in "home:home_wallpaper_0.jpg" "lock:unlock_wallpaper_0.jpg"; do
        sub="${kind%%:*}"
        fn="${kind#*:}"
        mf="$T_DIR/${slot}/system/${sub}/manifest.json"
        if [ -f "$mf" ] && grep -q '"image"' "$mf"; then
            sed -i 's/"type":[[:space:]]*"image"/"type": "longTake"/g' "$mf" 2>/dev/null || true
            echo "prep: restored $mf type -> longTake"
        fi
        src="$T_DIR/${slot}/system/${sub}/base/resources/${fn}"
        d_dir="$T_DIR/share/${SLOT}${sub}/base/resources"
        dst="${d_dir}/${SLOT}_${fn%.jpg}.astc"
        if [ -f "$src" ]; then
            mkdir -p "$d_dir"
            [ -f "$dst" ] || : > "$dst"
            mount --bind "$src" "$dst" && mount -o remount,bind,ro "$dst" && \
                echo "prep: ro bind-mounted wallpaper $dst -> $src"
        fi
    done
done
setsid sh -c '
T=/hmos-root/data/service/el1/public/themes/100
while true; do
    for pair in "A:a" "B:b"; do
        SLOT="${pair%%:*}"
        slot="${pair#*:}"
        [ -d "$T/${slot}/system/long_take" ] && rm -rf "$T/${slot}/system/long_take" 2>/dev/null || true
        for kind in "home:home_wallpaper_0.jpg" "lock:unlock_wallpaper_0.jpg"; do
            sub="${kind%%:*}"
            fn="${kind#*:}"
            src="$T/${slot}/system/${sub}/base/resources/${fn}"
            dst="$T/share/${SLOT}${sub}/base/resources/${SLOT}_${fn%.jpg}.astc"
            if [ -f "$src" ] && ! [ "$src" -ef "$dst" ]; then
                mkdir -p "$(dirname "$dst")" 2>/dev/null || true
                [ -f "$dst" ] || : > "$dst"
                umount "$dst" 2>/dev/null || true
                mount --bind "$src" "$dst" 2>/dev/null && mount -o remount,bind,ro "$dst" 2>/dev/null || true
            fi
        done
    done
    sleep 1
done
' </dev/null >/dev/null 2>&1 &

echo "prep: PC setup done (devicetype=$(grep -m1 '^const.product.devicetype=' "$R/sys_prod/etc/param/hw_defaults.para" 2>/dev/null), $(ls "$R/system/etc/init" | wc -l) init cfgs)"
