// SystemInfo_os2.cpp: ANGLE has no list of graphics cards on OS/2. Without it the GL backend takes
// vendor and device from the strings of OpenGL, as it does on Android.

#include "gpu_info_util/SystemInfo_internal.h"

#if defined(__OS2__)
namespace angle
{
bool GetSystemInfo(SystemInfo *info)
{
    return false;
}
}  // namespace angle
#endif
