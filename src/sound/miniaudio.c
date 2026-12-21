/* THE ONE TRANSLATION UNIT THAT COMPILES MINIAUDIO (#416).
 *
 * The configuration - which APIs and which backends - is the `lesh_sound`
 * target's compile definitions in CMakeLists.txt, not macros here, because
 * every file that includes `miniaudio.h` must see the same struct layouts.
 * See third_party/miniaudio/README.lesh.md. */
#define MINIAUDIO_IMPLEMENTATION
#include "miniaudio.h"
