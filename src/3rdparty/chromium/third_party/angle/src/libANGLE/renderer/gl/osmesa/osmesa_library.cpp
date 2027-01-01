// osmesa_library.cpp: loads OSMesa8.dll (OS/2) or libOSMesa.so (Linux, for the tests on the PC).

#include "libANGLE/renderer/gl/osmesa/osmesa_library.h"

#include <stdlib.h>

#if defined(__OS2__)
#    define INCL_DOSMODULEMGR
#    define INCL_DOSERRORS
#    include <os2.h>
#else
#    include <dlfcn.h>
#endif

namespace rx
{
namespace
{

template <typename T>
bool Assign(T &func, void *address)
{
    func = reinterpret_cast<T>(address);
    return func != nullptr;
}

template <typename Resolve>
void LoadAll(OSMesaLibrary &lib, Resolve resolve)
{
    lib.ok = Assign(lib.createContextAttribs, resolve("OSMesaCreateContextAttribs")) &&
             Assign(lib.destroyContext, resolve("OSMesaDestroyContext")) &&
             Assign(lib.makeCurrent, resolve("OSMesaMakeCurrent")) &&
             Assign(lib.getCurrentContext, resolve("OSMesaGetCurrentContext")) &&
             Assign(lib.getProcAddress, resolve("OSMesaGetProcAddress"));
    if (!lib.ok)
    {
        lib.error = "OSMesa does not have the functions that ANGLE needs.";
    }
}

OSMesaLibrary Load()
{
    OSMesaLibrary lib;

#if defined(__OS2__)
    HMODULE module = NULLHANDLE;
    char failed[CCHMAXPATH] = "";
    APIRET rc = DosLoadModule(reinterpret_cast<PSZ>(failed), sizeof(failed),
                              reinterpret_cast<PCSZ>("OSMESA8"), &module);
    if (rc != NO_ERROR)
    {
        lib.error = "OSMesa8.dll cannot be loaded, rc " + std::to_string(rc) + " " + failed;
        return lib;
    }
    LoadAll(lib, [module](const char *name) -> void * {
        PFN address             = nullptr;
        const std::string symbol = std::string("_") + name;
        if (DosQueryProcAddr(module, 0, reinterpret_cast<PCSZ>(symbol.c_str()), &address) != NO_ERROR)
        {
            return nullptr;
        }
        return reinterpret_cast<void *>(address);
    });
#else
    const char *path = getenv("ANGLE_OSMESA_LIBRARY");
    void *module     = dlopen(path ? path : "libOSMesa.so.8", RTLD_NOW | RTLD_LOCAL);
    if (!module)
    {
        const char *message = dlerror();
        lib.error = std::string("OSMesa cannot be loaded: ") + (message ? message : "");
        return lib;
    }
    LoadAll(lib, [module](const char *name) -> void * { return dlsym(module, name); });
#endif
    return lib;
}

}  // namespace

const OSMesaLibrary &GetOSMesaLibrary()
{
    static const OSMesaLibrary *library = new OSMesaLibrary(Load());
    return *library;
}

void MaskFpuExceptions()
{
#if defined(__i386__)
    unsigned short cw;
    __asm__ __volatile__("fnstcw %0" : "=m"(cw));
    if ((cw & 0x3f) != 0x3f)
    {
        cw |= 0x3f;
        __asm__ __volatile__("fnclex; fldcw %0" : : "m"(cw));
    }
#endif
}

}  // namespace rx
