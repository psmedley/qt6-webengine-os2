// DisplayOSMesa.cpp: see DisplayOSMesa.h. Modelled on the CGL backend of ANGLE.

#include "libANGLE/renderer/gl/osmesa/DisplayOSMesa.h"

#include "common/debug.h"
#include "libANGLE/Context.h"
#include "libANGLE/Display.h"
#include "libANGLE/Surface.h"
#include "libANGLE/renderer/gl/ContextGL.h"
#include "libANGLE/renderer/gl/FramebufferGL.h"
#include "libANGLE/renderer/gl/FunctionsGL.h"
#include "libANGLE/renderer/gl/RendererGL.h"
#include "libANGLE/renderer/gl/StateManagerGL.h"
#include "libANGLE/renderer/gl/SurfaceGL.h"
#include "libANGLE/renderer/gl/osmesa/osmesa_library.h"

namespace rx
{

namespace
{

// From GL/osmesa.h
constexpr int kOSMesaFormat       = 0x22;
constexpr int kOSMesaDepthBits    = 0x30;
constexpr int kOSMesaStencilBits  = 0x31;
constexpr int kOSMesaProfile      = 0x33;
constexpr int kOSMesaCore         = 0x34;
constexpr int kOSMesaCompat       = 0x35;
constexpr int kOSMesaMajorVersion = 0x36;
constexpr int kOSMesaMinorVersion = 0x37;

constexpr EGLint kMaxPbufferSize = 4096;

class FunctionsGLOSMesa : public FunctionsGL
{
  private:
    void *loadProcAddress(const std::string &function) const override
    {
        return reinterpret_cast<void *>(GetOSMesaLibrary().getProcAddress(function.c_str()));
    }
};

class PbufferSurfaceOSMesa : public SurfaceGL
{
  public:
    PbufferSurfaceOSMesa(const egl::SurfaceState &state,
                         RendererGL *renderer,
                         EGLint width,
                         EGLint height)
        : SurfaceGL(state),
          mWidth(width),
          mHeight(height),
          mFunctions(renderer->getFunctions()),
          mStateManager(renderer->getStateManager())
    {}

    ~PbufferSurfaceOSMesa() override
    {
        if (mFramebuffer != 0)
        {
            mStateManager->deleteFramebuffer(mFramebuffer);
        }
        if (mColor != 0)
        {
            mStateManager->deleteRenderbuffer(mColor);
        }
        if (mDepthStencil != 0)
        {
            mStateManager->deleteRenderbuffer(mDepthStencil);
        }
    }

    egl::Error initialize(const egl::Display *display) override
    {
        mFunctions->genRenderbuffers(1, &mColor);
        mStateManager->bindRenderbuffer(GL_RENDERBUFFER, mColor);
        mFunctions->renderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, mWidth, mHeight);

        mFunctions->genRenderbuffers(1, &mDepthStencil);
        mStateManager->bindRenderbuffer(GL_RENDERBUFFER, mDepthStencil);
        mFunctions->renderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, mWidth, mHeight);

        mFunctions->genFramebuffers(1, &mFramebuffer);
        mStateManager->bindFramebuffer(GL_FRAMEBUFFER, mFramebuffer);
        mFunctions->framebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER,
                                            mColor);
        mFunctions->framebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT,
                                            GL_RENDERBUFFER, mDepthStencil);
        // Without memory for the buffers the framebuffer is not complete.
        if (mFunctions->checkFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        {
            return egl::Error(EGL_BAD_ALLOC, "Could not create the buffers of the pbuffer.");
        }
        return egl::NoError();
    }

    egl::Error makeCurrent(const gl::Context *context) override { return egl::NoError(); }
    egl::Error swap(const gl::Context *context, SurfaceSwapFeedback *feedback) override
    {
        return egl::NoError();
    }
    egl::Error postSubBuffer(const gl::Context *context,
                             EGLint x,
                             EGLint y,
                             EGLint width,
                             EGLint height) override
    {
        return egl::NoError();
    }
    egl::Error querySurfacePointerANGLE(EGLint attribute, void **value) override
    {
        *value = nullptr;
        return egl::NoError();
    }
    egl::Error bindTexImage(const gl::Context *context,
                            gl::Texture *texture,
                            EGLint buffer) override
    {
        return egl::Error(EGL_BAD_SURFACE, "Pbuffers cannot be bound to a texture.");
    }
    egl::Error releaseTexImage(const gl::Context *context, EGLint buffer) override
    {
        return egl::Error(EGL_BAD_SURFACE, "Pbuffers cannot be bound to a texture.");
    }
    void setSwapInterval(const egl::Display *display, EGLint interval) override {}

    gl::Extents getSize() const override { return gl::Extents(mWidth, mHeight, 1); }
    EGLint isPostSubBufferSupported() const override { return EGL_FALSE; }
    EGLint getSwapBehavior() const override { return EGL_BUFFER_PRESERVED; }

    egl::Error attachToFramebuffer(const gl::Context *context,
                                   gl::Framebuffer *framebuffer) override
    {
        GetImplAs<FramebufferGL>(framebuffer)->setFramebufferID(mFramebuffer);
        return egl::NoError();
    }
    egl::Error detachFromFramebuffer(const gl::Context *context,
                                     gl::Framebuffer *framebuffer) override
    {
        GetImplAs<FramebufferGL>(framebuffer)->setFramebufferID(0);
        return egl::NoError();
    }

  private:
    const EGLint mWidth;
    const EGLint mHeight;
    const FunctionsGL *mFunctions;
    StateManagerGL *mStateManager;

    GLuint mFramebuffer  = 0;
    GLuint mColor        = 0;
    GLuint mDepthStencil = 0;
};

osmesa_context *CreateNativeContext(const OSMesaLibrary &mesa)
{
    const auto create = [&mesa](int profile, int major, int minor) {
        const int attribs[] = {kOSMesaFormat,
                               GL_RGBA,
                               kOSMesaDepthBits,
                               0,
                               kOSMesaStencilBits,
                               0,
                               kOSMesaProfile,
                               profile,
                               kOSMesaMajorVersion,
                               major,
                               kOSMesaMinorVersion,
                               minor,
                               0,
                               0};
        return mesa.createContextAttribs(attribs, nullptr);
    };

    // Mesa gives at least the version that was asked for, for the core profile the highest it has.
    // Old cards have no core profile; OpenGL 2.1 is enough for OpenGL ES 2.0.
    if (osmesa_context *context = create(kOSMesaCore, 3, 2))
    {
        return context;
    }
    return create(kOSMesaCompat, 2, 1);
}

}  // namespace

DisplayOSMesa::DisplayOSMesa(const egl::DisplayState &state)
    : DisplayGL(state), mContext(nullptr), mPicture{}
{}

DisplayOSMesa::~DisplayOSMesa() {}

egl::Error DisplayOSMesa::initialize(egl::Display *display)
{
    const OSMesaLibrary &mesa = GetOSMesaLibrary();
    if (!mesa.ok)
    {
        return egl::Error(EGL_NOT_INITIALIZED, std::string(mesa.error));
    }

    MaskFpuExceptions();
    mContext = CreateNativeContext(mesa);
    if (!mContext)
    {
        return egl::Error(EGL_NOT_INITIALIZED, "Could not create the OSMesa context.");
    }
    ANGLE_TRY(makeNativeCurrent());

    std::unique_ptr<FunctionsGL> functions(new FunctionsGLOSMesa());
    functions->initialize(display->getAttributeMap());

    mRenderer.reset(new RendererGL(std::move(functions), display->getAttributeMap(), this));

    if (mRenderer->getMaxSupportedESVersion() < gl::Version(2, 0))
    {
        return egl::Error(EGL_NOT_INITIALIZED, "OpenGL ES 2.0 is not supportable.");
    }
    return DisplayGL::initialize(display);
}

// Also called after initialize() has failed.
void DisplayOSMesa::terminate()
{
    DisplayGL::terminate();

    if (!mContext)
    {
        return;
    }
    const OSMesaLibrary &mesa = GetOSMesaLibrary();
    if (!makeNativeCurrent().isError())
    {
        mRenderer.reset();
    }
    mesa.makeCurrent(nullptr, nullptr, 0, 0, 0);
    mRenderer.reset();
    mesa.destroyContext(mContext);
    mContext = nullptr;
}

egl::Error DisplayOSMesa::makeNativeCurrent()
{
    MaskFpuExceptions();
    if (!GetOSMesaLibrary().makeCurrent(mContext, mPicture, GL_UNSIGNED_BYTE, kPixels, kPixels))
    {
        return egl::Error(EGL_BAD_ALLOC, "Could not make the OSMesa context current.");
    }
    return egl::NoError();
}

// ANGLE calls this at the start of every EGL function. Asking Mesa each time also covers other
// users of OSMesa in the same thread, such as QOpenGLWidget.
egl::Error DisplayOSMesa::prepareForCall()
{
    if (!mContext)
    {
        return egl::Error(EGL_NOT_INITIALIZED, "Context not allocated.");
    }
    MaskFpuExceptions();
    if (GetOSMesaLibrary().getCurrentContext() == mContext)
    {
        return egl::NoError();
    }
    return makeNativeCurrent();
}

egl::Error DisplayOSMesa::releaseThread()
{
    const OSMesaLibrary &mesa = GetOSMesaLibrary();
    if (mContext && mesa.getCurrentContext() == mContext)
    {
        mesa.makeCurrent(nullptr, nullptr, 0, 0, 0);
    }
    return egl::NoError();
}

SurfaceImpl *DisplayOSMesa::createWindowSurface(const egl::SurfaceState &state,
                                                EGLNativeWindowType window,
                                                const egl::AttributeMap &attribs)
{
    UNREACHABLE();  // isValidNativeWindow() refuses every window
    return nullptr;
}

SurfaceImpl *DisplayOSMesa::createPbufferSurface(const egl::SurfaceState &state,
                                                 const egl::AttributeMap &attribs)
{
    return new PbufferSurfaceOSMesa(state, mRenderer.get(),
                                    std::max(static_cast<EGLint>(attribs.get(EGL_WIDTH, 0)), 1),
                                    std::max(static_cast<EGLint>(attribs.get(EGL_HEIGHT, 0)), 1));
}

SurfaceImpl *DisplayOSMesa::createPixmapSurface(const egl::SurfaceState &state,
                                                NativePixmapType nativePixmap,
                                                const egl::AttributeMap &attribs)
{
    UNREACHABLE();  // no config has EGL_PIXMAP_BIT
    return nullptr;
}

ContextImpl *DisplayOSMesa::createContext(const gl::State &state,
                                          gl::ErrorSet *errorSet,
                                          const egl::Config *configuration,
                                          const gl::Context *shareContext,
                                          const egl::AttributeMap &attribs)
{
    return new ContextGL(state, errorSet, mRenderer,
                         RobustnessVideoMemoryPurgeStatus::NOT_REQUESTED);
}

egl::ConfigSet DisplayOSMesa::generateConfigs()
{
    const bool supportsES3 = getMaxSupportedESVersion() >= gl::Version(3, 0);

    egl::Config config;
    config.nativeVisualID   = 0;
    config.nativeVisualType = 0;
    config.nativeRenderable = EGL_TRUE;

    config.redSize     = 8;
    config.greenSize   = 8;
    config.blueSize    = 8;
    config.alphaSize   = 8;
    config.depthSize   = 24;
    config.stencilSize = 8;
    config.bufferSize  = 32;

    config.colorBufferType = EGL_RGB_BUFFER;
    config.luminanceSize   = 0;
    config.alphaMaskSize   = 0;
    config.transparentType = EGL_NONE;

    config.maxPBufferWidth  = kMaxPbufferSize;
    config.maxPBufferHeight = kMaxPbufferSize;
    config.maxPBufferPixels = kMaxPbufferSize * kMaxPbufferSize;

    config.configCaveat        = EGL_NONE;
    config.sampleBuffers       = 0;
    config.samples             = 0;
    config.level               = 0;
    config.bindToTextureRGB    = EGL_FALSE;
    config.bindToTextureRGBA   = EGL_FALSE;
    config.bindToTextureTarget = EGL_TEXTURE_2D;

    config.surfaceType = EGL_PBUFFER_BIT;

    config.minSwapInterval = 0;
    config.maxSwapInterval = 1;

    config.renderTargetFormat = GL_RGBA8;
    config.depthStencilFormat = GL_DEPTH24_STENCIL8;

    config.conformant     = EGL_OPENGL_ES2_BIT | (supportsES3 ? EGL_OPENGL_ES3_BIT_KHR : 0);
    config.renderableType = config.conformant;

    config.matchNativePixmap  = EGL_NONE;
    config.colorComponentType = EGL_COLOR_COMPONENT_TYPE_FIXED_EXT;

    egl::ConfigSet configs;
    configs.add(config);
    return configs;
}

bool DisplayOSMesa::testDeviceLost()
{
    return false;
}

egl::Error DisplayOSMesa::restoreLostDevice(const egl::Display *display)
{
    return egl::Error(EGL_BAD_DISPLAY);
}

bool DisplayOSMesa::isValidNativeWindow(EGLNativeWindowType window) const
{
    return false;
}

egl::Error DisplayOSMesa::waitClient(const gl::Context *context)
{
    return egl::NoError();
}

egl::Error DisplayOSMesa::waitNative(const gl::Context *context, EGLint engine)
{
    return egl::NoError();
}

gl::Version DisplayOSMesa::getMaxSupportedESVersion() const
{
    return mRenderer->getMaxSupportedESVersion();
}

void DisplayOSMesa::initializeFrontendFeatures(angle::FrontendFeatures *features) const
{
    mRenderer->initializeFrontendFeatures(features);
}

void DisplayOSMesa::populateFeatureList(angle::FeatureList *features)
{
    mRenderer->getFeatures().populateFeatureList(features);
}

RendererGL *DisplayOSMesa::getRenderer() const
{
    return mRenderer.get();
}

egl::Error DisplayOSMesa::makeCurrentSurfaceless(gl::Context *context)
{
    return egl::NoError();  // the OSMesa context is current already
}

void DisplayOSMesa::generateExtensions(egl::DisplayExtensions *outExtensions) const
{
    outExtensions->surfacelessContext = true;

    // Contexts are virtualized so textures and semaphores can be shared globally
    outExtensions->displayTextureShareGroup   = true;
    outExtensions->displaySemaphoreShareGroup = true;

    DisplayGL::generateExtensions(outExtensions);
}

void DisplayOSMesa::generateCaps(egl::Caps *outCaps) const
{
    outCaps->textureNPOT = true;
}

}  // namespace rx
