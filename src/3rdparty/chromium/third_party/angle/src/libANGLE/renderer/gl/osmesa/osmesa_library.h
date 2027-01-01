// osmesa_library.h: loads OSMesa at run time. Keeps <os2.h> and <dlfcn.h> away from ANGLE's headers.

#ifndef LIBANGLE_RENDERER_GL_OSMESA_OSMESA_LIBRARY_H_
#define LIBANGLE_RENDERER_GL_OSMESA_OSMESA_LIBRARY_H_

#include <string>

struct osmesa_context;

namespace rx
{

struct OSMesaLibrary
{
    osmesa_context *(*createContextAttribs)(const int *attribs, osmesa_context *share) = nullptr;
    void (*destroyContext)(osmesa_context *context)                                    = nullptr;
    unsigned char (*makeCurrent)(osmesa_context *context,
                                 void *buffer,
                                 unsigned type,
                                 int width,
                                 int height)                                           = nullptr;
    osmesa_context *(*getCurrentContext)()                                             = nullptr;
    void (*(*getProcAddress)(const char *name))()                                      = nullptr;

    bool ok = false;
    std::string error;
};

// Loaded once, never unloaded: backends of Mesa keep state for the whole process.
const OSMesaLibrary &GetOSMesaLibrary();

// Other code in the same thread (PM, Gpi) may switch x87 exceptions on. Mesa divides by zero on
// purpose. Does nothing where doubles are not computed with the x87.
void MaskFpuExceptions();

}  // namespace rx

#endif  // LIBANGLE_RENDERER_GL_OSMESA_OSMESA_LIBRARY_H_
