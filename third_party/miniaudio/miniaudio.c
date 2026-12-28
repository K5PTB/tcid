/* The implementation of miniaudio 0.11.26, https://miniaud.io, with one change:
 * on Linux it stops when a sound card is unplugged (search for "tcid:").
 * What is left out of it is set in tcid's CMakeLists.txt. */
#define MINIAUDIO_IMPLEMENTATION
#include "miniaudio.h"
