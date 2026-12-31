# Dual Screen on ArmadaOS (AYN Thor)

Proof of concept for the native 1.6.5 Linux Dual Screen edition.

ArmadaOS runs a separate compositor for each screen, so one Wayland connection never sees both.
This replacement `libAM2RThor.so` keeps the game on Steam's display and opens a second Wayland
connection to the bottom screen:

- `am2r-lower.c` implements the existing `Thor_*` functions. It reads the game's lower surface back
  on the game thread. A worker thread scales it, shows it through `wl_shm`, and returns touches.
- It tries `$AM2R_LOWER_DISPLAY`, then `armada-plasma-bottom`, then `gamescope-secondary`. With none
  of them, `Thor_Ready` returns 0 and the game runs without the map.
- `launch.sh` starts the runner on Steam's X display with the system's OpenGL. GL4ES, the private
  Xwayland and the AM2ARM launcher are not used.

Build on ARM64 Linux with gcc, pkg-config, wayland-scanner, libwayland-dev and wayland-protocols:
`sh build.sh`. Put the result in the installed game's `data` folder.

Tested on an AYN Thor from Steam: both pictures, gamepad, taps and pinch zoom on the map, full speed. Not
tested: rumble.
