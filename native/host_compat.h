/* host_compat.h - forced include (-include) of the Windows host build (build/build-host-win.ps1, mingw-w64
 * from w64devkit): the few POSIX calls whose Windows form differs. Never part of the Amiga build. */
#ifndef HOST_COMPAT_H
#define HOST_COMPAT_H
#ifdef _WIN32
#include <io.h>
#include <direct.h>
#define mkdir(p, m) _mkdir(p)
#endif
#endif
