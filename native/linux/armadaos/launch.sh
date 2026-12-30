#!/bin/sh
# Starts AM2ARM Dual Screen on ArmadaOS: the game on Steam's screen through the system's OpenGL, the map
# on the bottom screen through the libAM2RThor.so built here. Replaces AM2ARM's own launch.sh, which needs one
# compositor with both screens. Saves and settings: ~/.config/AM2RDualLinux.
set -eu
root=${AM2R_DUAL_DIR:-$HOME/Applications/AM2R-DualScreen}
saves=$HOME/.config/AM2RDualLinux
mkdir -p "$saves" "$root/state"
if [ ! -e "$saves/config.ini" ]; then
    printf '%s\n' '[Screen]' 'Fullscreen=1' 'Scale=0' 'VSync=1' 'Widescreen=1' 'PixelPerfect=0' 'Nano=0' \
        '[DualScreen]' 'DeviceProfile=0' '[Extras]' 'Controller=1' > "$saves/config.ini"
fi
[ -e "$saves/gamecontrollerdb.txt" ] || cp "$root/data/gamecontrollerdb.txt" "$saves/"
export AM2ARM_SAVE_DIR="$saves" AM2ARM_BROWSE_DIR="$HOME"
export LD_LIBRARY_PATH="$root/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
cd "$root/data"
exec ./runner -game "$root/data/game.unx" > "$root/state/game.log" 2>&1
