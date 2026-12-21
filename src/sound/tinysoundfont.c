/* THE ONE TRANSLATION UNIT THAT COMPILES TINYSOUNDFONT AND TINYMIDILOADER
 * (#416, phase 2), as C, with `-w` and none of lesh_options - as miniaudio.c.
 * Their configuration (no stdio: lesh reads every file itself and hands them
 * bytes) is the targets' compile definitions in CMakeLists.txt. See
 * third_party/tinysoundfont/README.lesh.md. */
#define TSF_IMPLEMENTATION
#include "tsf.h"
#define TML_IMPLEMENTATION
#include "tml.h"
