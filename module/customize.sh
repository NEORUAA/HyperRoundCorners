if [ "$ARCH" != "arm64" ]; then
    abort "Hyper Round Corners requires an arm64 build of HyperOS."
fi

set_perm "$MODPATH/system-packages" 0 0 0755 || abort "Could not set system-packages permissions."
set_perm "$MODPATH/hwui-cache" 0 0 0755 || abort "Could not set hwui-cache permissions."

# Preserve the active manager configuration and its system package snapshot.
for scope_file in scope.conf system-packages.list; do
    previous_scope_file="/data/adb/modules/hyperroundcorners/$scope_file"
    if [ ! -e "$MODPATH/$scope_file" ] &&
        [ ! -L "$previous_scope_file" ] && [ -f "$previous_scope_file" ]; then
        cp -p "$previous_scope_file" "$MODPATH/$scope_file" || abort "Could not preserve $scope_file."
    fi
done

if [ "${BOOTMODE:-false}" = true ]; then
    if ! sh "$MODPATH/service.sh" --hwui-cache; then
        ui_print "! Could not pre-cache the HWUI profile. It will be resolved on boot."
    fi
    if ! sh "$MODPATH/service.sh" --once && ! sh "$MODPATH/service.sh" --bootstrap; then
        ui_print "! Could not refresh the system package list. It will be retried on boot."
    fi
fi
