# How iOS gets its iPhone Duo screen on the Surface Duo 2

iOS 27.1 is built for the iPhone Duo (iPhone19,4), a folding phone. The Surface Duo 2 is presented to it as that phone in everything
but the size of the screen, which stays 2754x1892 pixels at scale 3: two panels of 1344 and the 66 pixel hinge between them. The
result is the iPhone Duo's own Home Screen: wide, widgets on the left, icons on the right, and time, status, dock and search button
down the right edge.

| What iOS looks for | Where it comes from |
| --- | --- |
| Which phone this is | `scripts/make-zeta-adt.py`: Apple's product properties in the device tree |
| An inner and an outer screen | `package/NativeLegacyDisplay.cpp`: the two panels are the inner screen; the outer one is described but never lit |
| How far the phone is open, and how it is held | `shell/zeta-orient.c`: open flat and held wide, until this phone's own sensors have drivers |
| Buttons and touch | `shell/display-control.c`, started by launchd (`phone/files.py`) |
| Files that may be read before the first unlock | `patches/xnu/zeta-no-protection-class.patch`: the storage has no data protection, and says so for each file |
| Complete folder listings | `patches/xnu/zeta-union-listing.patch`: `/usr/libexec` and `/usr/lib` are two folders on top of each other |
| Its apps installed, the search button on | `phone/usb.py`, `settle()`: once, during `./build.py install` |
| Its graphics calls | `package/NativeMetal-zzzzzzzzzzz-ios27-screens.patch`: rotated screen surfaces, bindings shared by a whole program |

## Changes in iOS's own code

The kernel makes these as it loads the code; they are part of `ios/text-fixups.xz`, next to the instructions this processor lacks.
Addresses are those of the 24A94425 shared cache.

| Address | Change |
| --- | --- |
| `199dd0f68`, `199dd0f88`, `223e65f00`-`223e65f68`, `1affd0e48`-`1affd0fc0` | the size of the panel and of what is drawn on it |
| `222b13d10`, `222b13d20`, and the panel's pixels beside them | the inner screen's status column |
| `1baeb3870`, `1baeb3878`, `223e66fa0`, `223678574` | content stays off the hinge at every angle (Apple's screen has no gap when flat), 22 points wide |
| `22341134c`, `223411354`, `2236743bc`, `223bc2574` | landscape is the first direction, for the Home Screen and its wallpaper |
| `1baedb69c` | the inner screen's direction from the ordinary orientation event, not from Apple's sensor chip |
| CoreMotion, `CLOrientationNotifier` | no crash without that chip |
| QuartzCore, secure camera light | never reported as present: a chip draws it on the iPhone, and this phone has no camera in the screen |
