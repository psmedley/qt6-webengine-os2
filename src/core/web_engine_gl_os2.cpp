// web_engine_gl_os2.cpp: decides whether WebGL is switched on. In a file of its own to keep <os2.h>
// away from the headers of Chromium.

#include <QtCore/qglobal.h>

#if defined(Q_OS_OS2)

#include <QtCore/qdebug.h>

#define OS2EMX_PLAIN_CHAR
#define INCL_DOSMODULEMGR
#define INCL_DOSERRORS
#include <os2.h>

namespace QtWebEngineCore {

// True with QTWEBENGINE_OS2_WEBGL=1 if OSMesa8.dll can be loaded. Asked several times while the
// command line is made, the answer must not change. The DLL stays loaded, ANGLE uses it later.
bool os2UseOSMesa()
{
    static const bool use = []() {
        if (qEnvironmentVariableIntValue("QTWEBENGINE_OS2_WEBGL") != 1)
            return false;

        HMODULE module = NULLHANDLE;
        char failed[CCHMAXPATH] = "";
        const APIRET rc = DosLoadModule(failed, sizeof(failed), "OSMESA8", &module);
        if (rc != NO_ERROR) {
            qWarning("QTWEBENGINE_OS2_WEBGL is set, but OSMesa8.dll cannot be loaded (rc %lu, %s). "
                     "There is no WebGL.", static_cast<unsigned long>(rc), failed);
            return false;
        }
        return true;
    }();
    return use;
}

} // namespace QtWebEngineCore

#endif // defined(Q_OS_OS2)
