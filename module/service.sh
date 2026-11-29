#!/system/bin/sh

case "$0" in
    */*) module_dir=${0%/*} ;;
    *) module_dir=. ;;
esac
destination="$module_dir/system-packages.list"
hwui_cache="$module_dir/hwui-profile.cache"
hwui_lib="/system/lib64/libhwui.so"

has_snapshot() {
    [ ! -L "$destination" ] && [ -f "$destination" ] && [ -s "$destination" ]
}

refresh_hwui_cache() {
    [ -x "$module_dir/hwui-cache" ] && [ -f "$hwui_lib" ] || return 1
    if [ ! -L "$hwui_cache" ] && [ -f "$hwui_cache" ] &&
        "$module_dir/hwui-cache" --match "$hwui_lib" "$hwui_cache" 2>/dev/null; then
        return 0
    fi
    umask 077
    cache_temp=$(mktemp "$module_dir/.hwui-profile.XXXXXX") || return 1
    if "$module_dir/hwui-cache" "$hwui_lib" > "$cache_temp" 2>/dev/null &&
        [ -s "$cache_temp" ] && mv -fT "$cache_temp" "$hwui_cache"; then
        /system/bin/log -t HyperRoundCorners 'Cached verified HWUI profile for current firmware.'
        return 0
    fi
    rm -f "$cache_temp"
    return 1
}

if [ "${1:-}" = "--hwui-cache" ]; then
    refresh_hwui_cache
    exit $?
fi

if [ "${1:-}" = "--bootstrap" ]; then
    refresh_hwui_cache || true
    if has_snapshot; then
        exit 0
    fi
fi

umask 077
temp=$(mktemp "$module_dir/.system-packages.XXXXXX") || exit 1
trap 'rm -f "$temp"' 0

publish() {
    test -s "$temp" && mv -fT "$temp" "$destination"
}

refresh() {
    # Binder writes command output into a pipe rather than the private module file.
    packages=$(cmd package list packages -s -u 2>/dev/null) &&
        printf '%s\n' "$packages" | sed -n 's/^package://p' > "$temp" &&
        publish
}

case "${1:-}" in
    --bootstrap)
        # Before Zygote, PackageManager is unavailable. Use its persisted flags.
        if "$module_dir/system-packages" /data/system/packages-backup.xml \
            /data/system/packages.xml /data/system/packages.xml.reservecopy \
            /data/system/packages.xml.fallback > "$temp"; then
            if has_snapshot; then
                exit 0
            fi
            if publish; then
                /system/bin/log -t HyperRoundCorners 'Seeded the system package list from PackageManager settings.'
                exit 0
            fi
        fi
        printf '%s\n' 'HyperRoundCorners: Could not seed the early system package list.' >&2
        exit 1
        ;;
    --once)
        refresh
        exit $?
        ;;
esac

# Refresh the early snapshot once PackageManager is ready.
for delay in 0 1 1 2 2 4 4 8 8; do
    sleep "$delay"
    if refresh; then
        exit 0
    fi
done

printf '%s\n' 'HyperRoundCorners: Could not refresh the system package list.' >&2
exit 1
