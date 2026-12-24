#!/usr/bin/env python3
"""Let Ozone headless allocate/import GBM DMA-BUF native pixmaps.

Opt-in via env OZONE_HEADLESS_RENDER_NODE=auto|/dev/dri/renderDNNN (inherited by
the GPU process; command-line switches are not forwarded unless allow-listed).
Without the env var, headless behaves exactly as upstream.

Usage: apply_headless_gbm.py <chromium/src>   (idempotent)
"""
import pathlib
import sys

SRC = pathlib.Path(sys.argv[1])
MARK = "KODI_HEADLESS_GBM"


def edit(rel, pairs):
    p = SRC / rel
    s = p.read_text()
    if MARK in s:
        print(f"skip (already patched): {rel}")
        return
    for old, new in pairs:
        if s.count(old) != 1:
            sys.exit(f"anchor not unique/found in {rel}:\n{old}")
        s = s.replace(old, new)
    p.write_text(s)
    print(f"patched: {rel}")


# ---------------------------------------------------------------- header
edit("ui/ozone/platform/headless/headless_surface_factory.h", [
    ("""      std::optional<gfx::Size> framebuffer_size) override;

 private:""",
     """      std::optional<gfx::Size> framebuffer_size) override;
  // KODI_HEADLESS_GBM: dmabuf native pixmaps on a DRM render node.
  bool CanCreateNativePixmapForFormat(viz::SharedImageFormat format) override;
  scoped_refptr<gfx::NativePixmap> CreateNativePixmapFromHandle(
      gfx::AcceleratedWidget widget,
      gfx::Size size,
      viz::SharedImageFormat format,
      gfx::NativePixmapHandle handle) override;
  bool IsFormatSupportedForTexturing(
      viz::SharedImageFormat format) const override;

  // True when OZONE_HEADLESS_RENDER_NODE is set and a GBM device was opened.
  // Opens the device lazily; only call from the GPU process.
  static bool HasGbmDevice();

 private:"""),
])

# ---------------------------------------------------------------- impl
edit("ui/ozone/platform/headless/headless_surface_factory.cc", [
    ('#include "ui/gfx/native_pixmap.h"\n',
     '''#include "ui/gfx/native_pixmap.h"

// KODI_HEADLESS_GBM
#if BUILDFLAG(IS_LINUX)
#include <fcntl.h>
#include <stdlib.h>
#include <unistd.h>

#include "base/no_destructor.h"
#include "base/posix/eintr_wrapper.h"
#include "base/strings/string_number_conversions.h"
#include "ui/gfx/linux/drm_util_linux.h"
#include "ui/gfx/linux/gbm_buffer.h"
#include "ui/gfx/linux/gbm_device.h"
#include "ui/gfx/linux/gbm_util.h"
#include "ui/gfx/linux/gbm_wrapper.h"
#include "ui/gfx/linux/native_pixmap_dmabuf.h"
#include "ui/gl/gl_bindings.h"
#include "ui/gl/gl_display.h"
#include "ui/gl/gl_implementation.h"
#include "ui/gl/gl_surface_egl.h"
#include "ui/ozone/common/native_pixmap_egl_binding.h"
#endif
'''),
    ("class GLOzoneEGLHeadless : public GLOzoneEGL {",
     '''#if BUILDFLAG(IS_LINUX)
// GBM device on a DRM render node (KODI_HEADLESS_GBM).
class HeadlessGbm {
 public:
  static HeadlessGbm* Get() {
    static base::NoDestructor<HeadlessGbm> instance;
    return instance.get();
  }
  GbmDevice* device() const { return device_.get(); }

 private:
  friend class base::NoDestructor<HeadlessGbm>;
  HeadlessGbm() {
    const char* env = getenv("OZONE_HEADLESS_RENDER_NODE");
    if (!env || !*env) {
      return;
    }
    std::vector<std::string> candidates;
    if (std::string(env) != "auto") {
      candidates.push_back(env);
    } else {
      for (int i = 128; i < 136; ++i) {
        candidates.push_back("/dev/dri/renderD" + base::NumberToString(i));
      }
    }
    for (const auto& path : candidates) {
      int fd = HANDLE_EINTR(open(path.c_str(), O_RDWR | O_CLOEXEC));
      if (fd < 0) {
        continue;
      }
      device_ = CreateGbmDevice(fd);
      if (device_) {
        fd_ = fd;  // Owned for the process lifetime.
        LOG(WARNING) << "Ozone headless: GBM native pixmaps on " << path;
        return;
      }
      close(fd);
    }
    LOG(ERROR) << "Ozone headless: no usable DRM render node for GBM";
  }

  std::unique_ptr<GbmDevice> device_;
  int fd_ = -1;
};
#endif  // BUILDFLAG(IS_LINUX)

class GLOzoneEGLHeadless : public GLOzoneEGL {'''),
    ("""  // GLOzone:
  scoped_refptr<gl::GLSurface> CreateViewGLSurface(
      gl::GLDisplay* display,
      gfx::AcceleratedWidget window) override {
    return gl::InitializeGLSurface(base::MakeRefCounted<FileGLSurface>(""",
     """  // GLOzone:
#if BUILDFLAG(IS_LINUX)
  bool InitializeStaticGLBindings(
      const gl::GLImplementationParts& implementation) override {
    is_software_ = gl::IsSoftwareGLImplementation(implementation);
    return GLOzoneEGL::InitializeStaticGLBindings(implementation);
  }

  bool CanImportNativePixmap(viz::SharedImageFormat format) override {
    if (is_software_ || !HeadlessGbm::Get()->device()) {
      return false;
    }
    gl::GLDisplayEGL* display = gl::GLSurfaceEGL::GetGLDisplayEGL();
    if (!display || !display->ext->b_EGL_EXT_image_dma_buf_import) {
      return false;
    }
    return NativePixmapEGLBinding::IsSharedImageFormatSupported(format);
  }

  std::unique_ptr<NativePixmapGLBinding> ImportNativePixmap(
      scoped_refptr<gfx::NativePixmap> pixmap,
      viz::SharedImageFormat format,
      std::optional<int> plane_index,
      gfx::Size size,
      const gfx::ColorSpace& color_space,
      GLenum target,
      GLuint texture_id) override {
    return NativePixmapEGLBinding::Create(pixmap, format, plane_index, size,
                                          color_space, target, texture_id);
  }
#endif  // BUILDFLAG(IS_LINUX)

  scoped_refptr<gl::GLSurface> CreateViewGLSurface(
      gl::GLDisplay* display,
      gfx::AcceleratedWidget window) override {
    return gl::InitializeGLSurface(base::MakeRefCounted<FileGLSurface>("""),
    (""" private:
  base::FilePath base_path_;
};

}  // namespace""",
     """ private:
  base::FilePath base_path_;
#if BUILDFLAG(IS_LINUX)
  bool is_software_ = false;
#endif
};

}  // namespace"""),
    ("""    std::optional<gfx::Size> framebuffer_size) {
  return new TestPixmap(format);
}""",
     """    std::optional<gfx::Size> framebuffer_size) {
#if BUILDFLAG(IS_LINUX)
  if (GbmDevice* gbm = HeadlessGbm::Get()->device()) {
    auto buffer = gbm->CreateBuffer(GetFourCCFormatFromSharedImageFormat(format),
                                    size, BufferUsageToGbmFlags(usage));
    if (!buffer) {
      LOG(ERROR) << "Ozone headless: gbm CreateBuffer failed: "
                 << format.ToString() << " " << size.ToString()
                 << " usage=" << static_cast<int>(usage);
      return nullptr;
    }
    gfx::NativePixmapHandle handle = buffer->ExportHandle();
    if (handle.planes.empty()) {
      return nullptr;
    }
    return base::MakeRefCounted<gfx::NativePixmapDmaBuf>(size, format,
                                                         std::move(handle));
  }
#endif
  return new TestPixmap(format);
}

bool HeadlessSurfaceFactory::CanCreateNativePixmapForFormat(
    viz::SharedImageFormat format) {
#if BUILDFLAG(IS_LINUX)
  if (GbmDevice* gbm = HeadlessGbm::Get()->device()) {
    return gbm->CanCreateBufferForFormat(
        GetFourCCFormatFromSharedImageFormat(format));
  }
#endif
  return SurfaceFactoryOzone::CanCreateNativePixmapForFormat(format);
}

scoped_refptr<gfx::NativePixmap>
HeadlessSurfaceFactory::CreateNativePixmapFromHandle(
    gfx::AcceleratedWidget widget,
    gfx::Size size,
    viz::SharedImageFormat format,
    gfx::NativePixmapHandle handle) {
#if BUILDFLAG(IS_LINUX)
  if (GbmDevice* gbm = HeadlessGbm::Get()->device()) {
    auto buffer = gbm->CreateBufferFromHandle(
        GetFourCCFormatFromSharedImageFormat(format), size, std::move(handle));
    if (!buffer) {
      return nullptr;
    }
    gfx::NativePixmapHandle buffer_handle = buffer->ExportHandle();
    if (buffer_handle.planes.empty()) {
      return nullptr;
    }
    return base::MakeRefCounted<gfx::NativePixmapDmaBuf>(
        size, format, std::move(buffer_handle));
  }
#endif
  return SurfaceFactoryOzone::CreateNativePixmapFromHandle(
      widget, size, format, std::move(handle));
}

bool HeadlessSurfaceFactory::IsFormatSupportedForTexturing(
    viz::SharedImageFormat format) const {
#if BUILDFLAG(IS_LINUX)
  if (GbmDevice* gbm = HeadlessGbm::Get()->device()) {
    return gbm->CanCreateBufferForFormat(
        GetFourCCFormatFromSharedImageFormat(format));
  }
#endif
  return SurfaceFactoryOzone::IsFormatSupportedForTexturing(format);
}

// static
bool HeadlessSurfaceFactory::HasGbmDevice() {
#if BUILDFLAG(IS_LINUX)
  return HeadlessGbm::Get()->device() != nullptr;
#else
  return false;
#endif
}"""),
])

# ---------------------------------------------------------------- platform
edit("ui/ozone/platform/headless/ozone_platform_headless.cc", [
    ("""  bool InitializeUI(const InitParams& params) override {
    window_manager_ = std::make_unique<HeadlessWindowManager>();""",
     """  // KODI_HEADLESS_GBM: advertise native pixmaps in the GPU process so that
  // gpu::SharedImageFactory creates the OzoneImageBackingFactory.
  const PlatformRuntimeProperties& GetPlatformRuntimeProperties() override {
    static OzonePlatform::PlatformRuntimeProperties properties;
    if (has_initialized_gpu() && HeadlessSurfaceFactory::HasGbmDevice()) {
      properties.supports_native_pixmaps = true;
    }
    return properties;
  }

  bool InitializeUI(const InitParams& params) override {
    window_manager_ = std::make_unique<HeadlessWindowManager>();"""),
])

# ---------------------------------------------------------------- client factory
edit("ui/ozone/platform/headless/client_native_pixmap_factory_headless.cc", [
    ('#include "ui/ozone/common/stub_client_native_pixmap_factory.h"',
     '''#include "ui/ozone/common/stub_client_native_pixmap_factory.h"

// KODI_HEADLESS_GBM
#include "build/build_config.h"
#if BUILDFLAG(IS_LINUX)
#include "ui/gfx/linux/client_native_pixmap_factory_dmabuf.h"
#endif'''),
    ("""  return CreateStubClientNativePixmapFactory();""",
     """#if BUILDFLAG(IS_LINUX)
  return gfx::CreateClientNativePixmapFactoryDmabuf();
#else
  return CreateStubClientNativePixmapFactory();
#endif"""),
])

# ---------------------------------------------------------------- BUILD.gn
edit("ui/ozone/platform/headless/BUILD.gn", [
    ("""  if (is_fuchsia) {
    deps += [ "//ui/base/ime/fuchsia" ]
  }""",
     """  if (is_fuchsia) {
    deps += [ "//ui/base/ime/fuchsia" ]
  }

  # KODI_HEADLESS_GBM
  if (is_linux) {
    deps += [
      "//ui/gfx",
      "//ui/gfx:memory_buffer",
      "//ui/gfx/linux:drm",
      "//ui/gfx/linux:gbm",
      "//ui/gl",
    ]
  }"""),
])
print("done")
