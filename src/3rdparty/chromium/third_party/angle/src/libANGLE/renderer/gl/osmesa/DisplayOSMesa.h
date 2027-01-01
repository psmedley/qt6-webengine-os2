// DisplayOSMesa.h: EGL display of ANGLE on top of OSMesa, desktop OpenGL without a window system.
//
// One OSMesa context serves all contexts of ANGLE ("virtual contexts", as the CGL and WGL backends
// do it). Everything is drawn into framebuffer objects; the picture that OSMesa itself wants is a
// few unused pixels. There are pbuffers and surfaceless contexts, but no windows.

#ifndef LIBANGLE_RENDERER_GL_OSMESA_DISPLAYOSMESA_H_
#define LIBANGLE_RENDERER_GL_OSMESA_DISPLAYOSMESA_H_

#include "libANGLE/renderer/gl/DisplayGL.h"

struct osmesa_context;

namespace rx
{

class DisplayOSMesa : public DisplayGL
{
  public:
    DisplayOSMesa(const egl::DisplayState &state);
    ~DisplayOSMesa() override;

    egl::Error initialize(egl::Display *display) override;
    void terminate() override;
    egl::Error prepareForCall() override;
    egl::Error releaseThread() override;

    SurfaceImpl *createWindowSurface(const egl::SurfaceState &state,
                                     EGLNativeWindowType window,
                                     const egl::AttributeMap &attribs) override;
    SurfaceImpl *createPbufferSurface(const egl::SurfaceState &state,
                                      const egl::AttributeMap &attribs) override;
    SurfaceImpl *createPixmapSurface(const egl::SurfaceState &state,
                                     NativePixmapType nativePixmap,
                                     const egl::AttributeMap &attribs) override;

    ContextImpl *createContext(const gl::State &state,
                               gl::ErrorSet *errorSet,
                               const egl::Config *configuration,
                               const gl::Context *shareContext,
                               const egl::AttributeMap &attribs) override;

    egl::ConfigSet generateConfigs() override;

    bool testDeviceLost() override;
    egl::Error restoreLostDevice(const egl::Display *display) override;
    bool isValidNativeWindow(EGLNativeWindowType window) const override;

    egl::Error waitClient(const gl::Context *context) override;
    egl::Error waitNative(const gl::Context *context, EGLint engine) override;

    gl::Version getMaxSupportedESVersion() const override;

    void initializeFrontendFeatures(angle::FrontendFeatures *features) const override;
    void populateFeatureList(angle::FeatureList *features) override;

    RendererGL *getRenderer() const override;

  private:
    egl::Error makeCurrentSurfaceless(gl::Context *context) override;
    void generateExtensions(egl::DisplayExtensions *outExtensions) const override;
    void generateCaps(egl::Caps *outCaps) const override;

    egl::Error makeNativeCurrent();

    static constexpr int kPixels = 8;

    std::shared_ptr<RendererGL> mRenderer;
    osmesa_context *mContext;
    unsigned int mPicture[kPixels * kPixels];
};

}  // namespace rx

#endif  // LIBANGLE_RENDERER_GL_OSMESA_DISPLAYOSMESA_H_
