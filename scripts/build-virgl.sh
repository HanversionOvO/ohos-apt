#!/usr/bin/env bash
set -euo pipefail

# Build native HarmonyOS (musl aarch64) virgl_test_server backed by the real
# HUAWEI Maleoon 916 GPU (/system/lib64/libEGL.so + /system/lib64/libGLESv3.so).
# Bridges Ubuntu Mesa's GALLIUM_DRIVER=virpipe over a local Unix socket + SHM fd.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
PROJECT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"

BUILD_ROOT="${APT_OHOS_BUILD_DIR:-/tmp/apt-ohos-build}"
WORK="$BUILD_ROOT/virgl"
OUT_DIR="$BUILD_ROOT/virgl-out"
PREFIX="$WORK/stage"
SDK_NATIVE="${OHOS_SDK_NATIVE:-/storage/Users/currentUser/.harmonybrew/opt/ohos-sdk-native}"
NINJA_BIN="${NINJA_BIN:-$SDK_NATIVE/build-tools/cmake/bin/ninja}"
CC_BIN="${CC:-/storage/Users/currentUser/.harmonybrew/bin/clang}"
MIRROR="${UBUNTU_SRC_MIRROR:-https://mirrors.tuna.tsinghua.edu.cn/ubuntu/pool/main}"

mkdir -p "$WORK/src" "$PREFIX" "$OUT_DIR"

if [[ ! -x "$WORK/venv/bin/meson" ]] || ! "$WORK/venv/bin/python3" -c "import yaml" 2>/dev/null; then
    echo "==> Creating isolated meson + pyyaml build venv..."
    [[ -x "$WORK/venv/bin/python3" ]] || python3 -m venv "$WORK/venv"
    "$WORK/venv/bin/pip" install -q meson pyyaml
fi
MESON_BIN="$WORK/venv/bin/meson"

find_orig() {
    local sub="$1" prefix="$2"
    local listing
    listing=$(curl -fsSL "$MIRROR/$sub/" \
        | grep -oE "href=\"${prefix}_[^\"]*\.orig\.tar\.[a-z0-9]+\"" \
        | sed 's/href="//;s/"//' | sort -V | tail -n 1)
    echo "$MIRROR/$sub/$listing"
}

fetch_and_extract() {
    local sub="$1" prefix="$2"
    local existing
    existing=$(find "$WORK/src" -maxdepth 1 -mindepth 1 -type d -name "${prefix}-*" | head -n 1 || true)
    if [[ -n "$existing" ]]; then
        echo "$existing"
        return
    fi
    local url fname
    url="$(find_orig "$sub" "$prefix")"
    fname="$(basename "$url")"
    if [[ ! -f "$WORK/$fname" ]]; then
        echo "==> Downloading $fname..." >&2
        curl -fL --retry 3 "$url" -o "$WORK/$fname.part"
        mv "$WORK/$fname.part" "$WORK/$fname"
    fi
    tar -xf "$WORK/$fname" -C "$WORK/src"
    find "$WORK/src" -maxdepth 1 -mindepth 1 -type d -name "${prefix}-*" | head -n 1
}

EPOXY_SRC="$(fetch_and_extract libe/libepoxy libepoxy)"
VIRGL_SRC="$(fetch_and_extract v/virglrenderer virglrenderer)"

echo "==> Epoxy source: $EPOXY_SRC"
echo "==> Virglrenderer source: $VIRGL_SRC"

echo "==> Patching libepoxy for HarmonyOS (/system/lib64/libEGL.so + libGLESv3.so)..."
python3 - "$EPOXY_SRC/src/dispatch_common.c" <<'PY'
import sys
path = sys.argv[1]
txt = open(path, 'r').read()
marker = '#elif defined(__OHOS__)'
if marker not in txt:
    target = '#elif defined(__ANDROID__)\n'
    assert target in txt, 'Android marker not found in dispatch_common.c'
    patch = (
        '#elif defined(__OHOS__)\n'
        '#define GLX_LIB "/system/lib64/libGLESv3.so"\n'
        '#define EGL_LIB "/system/lib64/libEGL.so"\n'
        '#define GLES1_LIB "/system/lib64/libGLESv3.so"\n'
        '#define GLES2_LIB "/system/lib64/libGLESv3.so"\n'
        '#define OPENGL_LIB "/system/lib64/ndk/libGLv4.so"\n'
    )
    txt = txt.replace(target, patch + target, 1)
    open(path, 'w').write(txt)
    print('  patched dispatch_common.c')
else:
    print('  dispatch_common.c already patched')
PY

echo "==> Building static libepoxy (EGL + GLES3, no X11/GLX)..."
export CC="$CC_BIN"
export PATH="$WORK/venv/bin:$(dirname "$NINJA_BIN"):$PATH"
export PKG_CONFIG_PATH="$PREFIX/lib/pkgconfig:$PREFIX/lib64/pkgconfig"

if [[ ! -f "$PREFIX/lib/libepoxy.a" ]]; then
    rm -rf "$WORK/build-epoxy"
    "$MESON_BIN" setup "$WORK/build-epoxy" "$EPOXY_SRC" \
        --prefix="$PREFIX" \
        --libdir=lib \
        --buildtype=release \
        --default-library=static \
        -Dc_args="-O2 -D__OHOS__=1" \
        -Degl=yes \
        -Dglx=no \
        -Dx11=false \
        -Dtests=false \
        -Ddocs=false
    "$NINJA_BIN" -C "$WORK/build-epoxy" install
fi

echo "==> Patching virglrenderer for HarmonyOS surfaceless Maleoon 916 EGL + SHM fallback..."
python3 - "$VIRGL_SRC" <<'PY'
import os, sys

root = sys.argv[1]

# 1. meson.build: allow headless EGL without GBM on HarmonyOS
mb_path = os.path.join(root, 'meson.build')
mb = open(mb_path, 'r').read()
if 'APT_OHOS_EGL_NO_GBM' not in mb:
    old = """      if with_host_windows or with_host_darwin
         have_egl = true
      else
         if libdrm_dep.found()
            gbm_dep = dependency('gbm', version: '>= 18.0.0', required: require_egl)
         endif
         have_egl = gbm_dep.found() and cc.has_header('sys/mman.h', required: require_egl)
         conf_data.set('ENABLE_GBM', have_egl)

         if have_egl
            conf_data.set('ENABLE_GBM_ALLOCATION', 1)
         endif
      endif"""
    new = """      # APT_OHOS_EGL_NO_GBM: allow surfaceless EGL on HarmonyOS without GBM/DRM
      if with_host_windows or with_host_darwin
         have_egl = true
      else
         if libdrm_dep.found()
            gbm_dep = dependency('gbm', version: '>= 18.0.0', required: false)
         endif
         if gbm_dep.found() and cc.has_header('sys/mman.h', required: false)
            have_egl = true
            conf_data.set('ENABLE_GBM', true)
            conf_data.set('ENABLE_GBM_ALLOCATION', 1)
         else
            have_egl = true
            conf_data.set('ENABLE_GBM', false)
         endif
      endif"""
    assert old in mb, 'Could not find EGL/GBM block in virglrenderer meson.build'
    mb = mb.replace(old, new, 1)
    open(mb_path, 'w').write(mb)
    print('  patched meson.build')
else:
    print('  meson.build already patched')

# 2. vrend_winsys_egl.c:
#    - Request OpenGL ES 3.2 on HarmonyOS Maleoon 916 (instead of ES 2.0) to unlock full GL 4.3/GLES 3.2
#    - Disable EGL_ANDROID_native_fence_sync on headless HarmonyOS EGL (its sync_file fd never signals
#      without SurfaceFlinger/OHOS buffer queue; standard GL_ARB_sync / glClientWaitSync works cleanly!)
egl_path = os.path.join(root, 'src/vrend/vrend_winsys_egl.c')
egl = open(egl_path, 'r').read()
if 'APT_OHOS_GLES32_AND_SYNC' not in egl:
    # Request ES 3.2 context when gles=true (fallback to ES 2 if needed)
    old_ctx = """   static const EGLint ctx_att[] = {
      EGL_CONTEXT_CLIENT_VERSION, 2,
      EGL_NONE
   };"""
    new_ctx = """   /* APT_OHOS_GLES32_AND_SYNC */
   static const EGLint ctx_att[] = {
      EGL_CONTEXT_CLIENT_VERSION, 3,
      EGL_CONTEXT_MINOR_VERSION_KHR, 2,
      EGL_NONE
   };
   static const EGLint ctx_att_es2[] = {
      EGL_CONTEXT_CLIENT_VERSION, 2,
      EGL_NONE
   };"""
    assert old_ctx in egl, 'Could not find ctx_att in vrend_winsys_egl.c'
    egl = egl.replace(old_ctx, new_ctx, 1)

    old_bit = """   if (gles)
      conf_att[3] = EGL_OPENGL_ES2_BIT;"""
    new_bit = """   if (gles)
      conf_att[3] = EGL_OPENGL_ES3_BIT;"""
    assert old_bit in egl, 'Could not find conf_att[3] in vrend_winsys_egl.c'
    egl = egl.replace(old_bit, new_bit, 1)

    old_create = """   egl->egl_ctx = eglCreateContext(egl->egl_display, egl->egl_conf, EGL_NO_CONTEXT,
                                   ctx_att);"""
    new_create = """   egl->egl_ctx = eglCreateContext(egl->egl_display, egl->egl_conf, EGL_NO_CONTEXT,
                                   gles ? ctx_att : ctx_att_es2);
   if (!egl->egl_ctx)
      egl->egl_ctx = eglCreateContext(egl->egl_display, egl->egl_conf, EGL_NO_CONTEXT,
                                      ctx_att_es2);"""
    assert old_create in egl, 'Could not find eglCreateContext in vrend_winsys_egl.c'
    egl = egl.replace(old_create, new_create, 1)

    # Clear EGL_KHR_FENCE_SYNC_ANDROID so headless Maleoon EGL uses GLsync instead of dead sync_file fds
    old_fence = """   if (!virgl_egl_check_extensions(egl))
      goto fail;"""
    new_fence = """   /* Disable Android native fence sync on headless HarmonyOS EGL; use GLsync fences */
   egl->extension_bits &= ~EGL_KHR_FENCE_SYNC_ANDROID;

   if (!virgl_egl_check_extensions(egl))
      goto fail;"""
    assert old_fence in egl, 'Could not find check_extensions in vrend_winsys_egl.c'
    egl = egl.replace(old_fence, new_fence, 1)

    open(egl_path, 'w').write(egl)
    print('  patched vrend_winsys_egl.c (GLES 3.2 + GLsync)')
else:
    print('  vrend_winsys_egl.c already patched')

# 2b. vrend_winsys.c: allow surfaceless EGL init when HAVE_EPOXY_EGL_H is set without ENABLE_GBM
ws_path = os.path.join(root, 'src/vrend/vrend_winsys.c')
ws = open(ws_path, 'r').read()
if 'APT_OHOS_WINSYS_EGL_NO_GBM' not in ws:
    old = """      use_context = CONTEXT_EGL;
#else
      (void)preferred_fd;
      virgl_error("EGL is not supported on this platform\\n");"""
    new = """      use_context = CONTEXT_EGL;
#elif defined(HAVE_EPOXY_EGL_H)
      /* APT_OHOS_WINSYS_EGL_NO_GBM */
      (void)preferred_fd;
      egl = virgl_egl_init(EGL_DEFAULT_DISPLAY,
                           flags & VIRGL_RENDERER_USE_SURFACELESS,
                           flags & VIRGL_RENDERER_USE_GLES);
      if (!egl)
         return -1;
      use_context = CONTEXT_EGL;
#else
      (void)preferred_fd;
      virgl_error("EGL is not supported on this platform\\n");"""
    assert old in ws, 'Could not find EGL winsys block in vrend_winsys.c'
    ws = ws.replace(old, new, 1)
    open(ws_path, 'w').write(ws)
    print('  patched vrend_winsys.c')
else:
    print('  vrend_winsys.c already patched')

# 2c. vrend_renderer.c:
#     - Maleoon 916 reports GL_MAX_VERTEX_UNIFORM_BLOCKS=12 (ES 3.2 minimum);
#       reporting max+1 (13) lets Mesa st_extensions see MaxUniformBlocks=12, unlocking GLES 3.1+!
#     - Disable VIRGL_CAP_V2_IMPLICIT_MSAA on GLES: virglrenderer's EXT_multisampled_render_to_texture
#       lacks combined GL_DEPTH_STENCIL_ATTACHMENT handling, causing 0x8d56 INCOMPLETE_MULTISAMPLE
#       in Chrome/ANGLE/Skia. Standard GLES 3.1 explicit MSAA works cleanly on Maleoon 916!
#     - Gracefully ignore Mesa 25.2 transient handle=0 in vrend_clear_surface instead of
#       poisoning ctx->in_error (which kills the context with ENOTRECOVERABLE on next DRAW_VBO).
vr_path = os.path.join(root, 'src/vrend/vrend_renderer.c')
vr = open(vr_path, 'r').read()
if 'APT_OHOS_UBO_COUNT' not in vr:
    old = '      caps->v1.max_uniform_blocks = max + 1 - 1;'
    new = '      /* APT_OHOS_UBO_COUNT */ caps->v1.max_uniform_blocks = max < 13 ? max + 1 : max;'
    assert old in vr, 'Could not find max_uniform_blocks in vrend_renderer.c'
    vr = vr.replace(old, new, 1)
    print('  patched vrend_renderer.c (UBO count)')
if 'APT_OHOS_NO_IMPLICIT_MSAA' not in vr:
    old = '   if (has_feature(feat_implicit_msaa))\n       caps->v2.capability_bits_v2 |= VIRGL_CAP_V2_IMPLICIT_MSAA;'
    new = '   /* APT_OHOS_NO_IMPLICIT_MSAA */\n   if (has_feature(feat_implicit_msaa) && !vrend_state.use_gles)\n       caps->v2.capability_bits_v2 |= VIRGL_CAP_V2_IMPLICIT_MSAA;'
    assert old in vr, 'Could not find VIRGL_CAP_V2_IMPLICIT_MSAA in vrend_renderer.c'
    vr = vr.replace(old, new, 1)
    print('  patched vrend_renderer.c (disable broken GLES implicit MSAA)')
if 'APT_OHOS_CLEAR_SURFACE_ZERO' not in vr:
    old = """   if (!surf) {
      vrend_report_context_error(ctx, VIRGL_ERROR_CTX_ILLEGAL_SURFACE,
                                 surf_handle);
      return;
   }"""
    new = """   if (!surf) {
      /* APT_OHOS_CLEAR_SURFACE_ZERO */
      if (surf_handle == 0)
         return;
      vrend_report_context_error(ctx, VIRGL_ERROR_CTX_ILLEGAL_SURFACE,
                                 surf_handle);
      return;
   }"""
    assert old in vr, 'Could not find vrend_clear_surface lookup in vrend_renderer.c'
    vr = vr.replace(old, new, 1)
    print('  patched vrend_renderer.c (ignore transient handle 0 in clear_surface)')
if 'APT_OHOS_USE_INTEGER' not in vr:
    old = """static bool use_integer(void) {
   if (getenv("VIRGL_USE_INTEGER"))
      return true;"""
    new = """static bool use_integer(void) {
   /* APT_OHOS_USE_INTEGER: GLES 3.x strictly requires matching ivec4/uvec4 shader I/O
    * for glVertexAttribIFormat & integer FBOs (e.g. HUAWEI Maleoon 916, ARM Mali).
    * Without this, Skia Ganesh glyph atlas u16 vertex attributes get float-converted
    * and all GPU-rendered text glyphs vanish! */
   if (vrend_state.use_gles || getenv("VIRGL_USE_INTEGER"))
      return true;"""
    assert old in vr, 'Could not find use_integer in vrend_renderer.c'
    vr = vr.replace(old, new, 1)
    print('  patched vrend_renderer.c (enable use_integer on GLES 3.x for Maleoon 916)')
if 'APT_OHOS_FAST_BGRA_SWIZZLE' not in vr:
    old_swiz = """static void vrend_swizzle_data_bgra(uint64_t size, void *data) {
   const size_t bpp = 4;
   const size_t num_pixels = size / bpp;
   for (size_t i = 0; i < num_pixels; ++i) {
      unsigned char *pixel = ((unsigned char*)data) + i * bpp;
      unsigned char first  = *pixel;
      *pixel = *(pixel + 2);
      *(pixel + 2) = first;
   }
}"""
    new_swiz = """/* APT_OHOS_FAST_BGRA_SWIZZLE: 32-bit word swap + reusable per-thread scratch + GL_BGRA_EXT hw readback */
static void vrend_swizzle_data_bgra(uint64_t size, void *data) {
   uint32_t *p = (uint32_t *)data;
   const size_t num_pixels = (size_t)(size >> 2);
   for (size_t i = 0; i < num_pixels; ++i) {
      uint32_t v = p[i];
      p[i] = (v & 0xFF00FF00u) | ((v & 0x00FF0000u) >> 16) | ((v & 0x000000FFu) << 16);
   }
}

static __thread void *t_vrend_xfer_scratch = NULL;
static __thread size_t t_vrend_xfer_scratch_cap = 0;

static void *vrend_acquire_xfer_scratch(size_t size, bool *should_free) {
   if (size <= 64u * 1024u * 1024u) {
      if (size > t_vrend_xfer_scratch_cap) {
         void *nb = realloc(t_vrend_xfer_scratch, size);
         if (!nb) return NULL;
         t_vrend_xfer_scratch = nb;
         t_vrend_xfer_scratch_cap = size;
      }
      *should_free = false;
      return t_vrend_xfer_scratch;
   }
   *should_free = true;
   return malloc(size);
}"""
    assert old_swiz in vr, 'Could not find vrend_swizzle_data_bgra'
    vr = vr.replace(old_swiz, new_swiz, 1)
    vr = vr.replace(
        "      GLenum glformat;\n      GLenum gltype;\n      int need_temp = 0;",
        "      GLenum glformat;\n      GLenum gltype;\n      int need_temp = 0;\n      bool free_temp = false;",
        1,
    )
    vr = vr.replace(
        "         data = malloc(send_size);\n         if (!data) {\n            virgl_error(\"Memory allocation failed for %\"PRIu64\"\\n\", send_size);",
        "         data = vrend_acquire_xfer_scratch((size_t)send_size, &free_temp);\n         if (!data) {\n            virgl_error(\"Memory allocation failed for %\"PRIu64\"\\n\", send_size);",
        1,
    )
    vr = vr.replace("      if (need_temp)\n         free(data);", "      if (need_temp && free_temp)\n         free(data);", 1)
    vr = vr.replace(
        "if (format != GL_RGBA && format != GL_RGBA_INTEGER) {",
        "if (format != GL_RGBA && format != GL_RGBA_INTEGER && format != GL_BGRA_EXT) {",
        1,
    )
    vr = vr.replace(
        "   char *myptr = (char*)iov[0].iov_base + info->offset;\n   int need_temp = 0;\n   char *data;",
        "   char *myptr = (char*)iov[0].iov_base + info->offset;\n   int need_temp = 0;\n   bool free_temp = false;\n   bool hw_bgra_read = false;\n   char *data;",
        1,
    )
    old_rp = """   if (vrend_state.use_gles && vrend_format_is_bgra(res->base.format))
      need_temp = true;

   if (need_temp) {
      send_size = util_format_get_nblocks(res->base.format, info->box->width, info->box->height);
      send_size *= info->box->depth;
      send_size *= util_format_get_blocksize(res->base.format);

      /* glReadnPixels only supports a buffer size of GLsizei = uint32_t, anything larger
       * is bogous */
      if (send_size > UINT_MAX) {
         virgl_error("Readback size out of range %"PRIu64"\\n", send_size);
         return EINVAL;
      }

      data = malloc(send_size);"""
    new_rp = """   if (vrend_state.use_gles && vrend_format_is_bgra(res->base.format)) {
      static int s_has_read_bgra = -1;
      if (s_has_read_bgra < 0)
         s_has_read_bgra = epoxy_has_gl_extension("GL_EXT_read_format_bgra") ? 1 : 0;
      if (s_has_read_bgra && format == GL_RGBA && type == GL_UNSIGNED_BYTE) {
         format = GL_BGRA_EXT;
         hw_bgra_read = true;
      } else {
         need_temp = true;
      }
   }

   if (need_temp) {
      send_size = util_format_get_nblocks(res->base.format, info->box->width, info->box->height);
      send_size *= info->box->depth;
      send_size *= util_format_get_blocksize(res->base.format);

      /* glReadnPixels only supports a buffer size of GLsizei = uint32_t, anything larger
       * is bogous */
      if (send_size > UINT_MAX) {
         virgl_error("Readback size out of range %"PRIu64"\\n", send_size);
         return EINVAL;
      }

      data = vrend_acquire_xfer_scratch((size_t)send_size, &free_temp);"""
    assert old_rp in vr, 'Could not find readpixels BGRA block'
    vr = vr.replace(old_rp, new_rp, 1)
    vr = vr.replace(
        "   if (vrend_state.use_gles && vrend_format_is_bgra(res->base.format)) {\n      VREND_DEBUG(dbg_bgra",
        "   if (vrend_state.use_gles && vrend_format_is_bgra(res->base.format) && !hw_bgra_read) {\n      VREND_DEBUG(dbg_bgra",
        1,
    )
    vr = vr.replace(
        "      write_transfer_data(&res->base, iov, num_iovs, data,\n                          info->stride, info->box, info->level, info->offset,\n                          separate_invert);\n      free(data);",
        "      write_transfer_data(&res->base, iov, num_iovs, data,\n                          info->stride, info->box, info->level, info->offset,\n                          separate_invert);\n      if (free_temp)\n         free(data);",
        1,
    )
    print('  patched vrend_renderer.c (GL_BGRA_EXT hw readback + reusable scratch + fast swizzle)')
open(vr_path, 'w').write(vr)

# 3. vtest_shm.c: fallback from memfd_create to unlinked shm file on hmfs for zero-copy SCM_RIGHTS
shm_path = os.path.join(root, 'vtest/vtest_shm.c')
shm = open(shm_path, 'r').read()
if 'APT_OHOS_SHM_FALLBACK' not in shm:
    patched_shm = r'''/* APT_OHOS_SHM_FALLBACK */
#include "util.h"
#include "vtest_shm.h"

#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/syscall.h>
#include <unistd.h>

static int vtest_create_shm_fd(const char *name)
{
   int fd = -1;
#ifdef __NR_memfd_create
   fd = (int)syscall(__NR_memfd_create, name, MFD_ALLOW_SEALING);
   if (fd >= 0)
      return fd;
#endif
   const char *dir = getenv("VTEST_SHM_DIR");
   if (!dir || !dir[0])
      dir = "/opt/apt-ohos/tmp";
   char path[512];
   snprintf(path, sizeof(path), "%s/.vtest-shm-XXXXXX", dir);
   fd = mkstemp(path);
   if (fd >= 0) {
      unlink(path);
      int fl = fcntl(fd, F_GETFD);
      if (fl >= 0)
         fcntl(fd, F_SETFD, fl | FD_CLOEXEC);
   }
   return fd;
}

int vtest_new_shm(uint32_t handle, size_t size)
{
   int fd, ret;
   char str[64];
   snprintf(str, sizeof(str), "vtest-res-%u", handle);

   fd = vtest_create_shm_fd(str);
   if (fd < 0) {
      return report_failed_call("vtest_create_shm_fd", -errno);
   }

   ret = ftruncate(fd, size);
   if (ret < 0) {
      close(fd);
      return report_failed_call("ftruncate", -errno);
   }

   return fd;
}

int vtest_shm_check(void)
{
   int fd = vtest_create_shm_fd("test");
   if (fd >= 0) {
      close(fd);
      return 1;
   }
   return 0;
}
'''
    open(shm_path, 'w').write(patched_shm)
    print('  patched vtest_shm.c')
else:
    print('  vtest_shm.c already patched')
PY

echo "==> Building virglrenderer + virgl_test_server..."
rm -rf "$WORK/build-virgl"
"$MESON_BIN" setup "$WORK/build-virgl" "$VIRGL_SRC" \
    --prefix="$PREFIX" \
    --libdir=lib \
    --buildtype=release \
    --default-library=static \
    -Dc_args="-O2 -D__OHOS__=1" \
    -Dplatforms=egl \
    -Dvenus=false \
    -Dvideo=false \
    -Dtests=false \
    -Dcheck-gl-errors=false
"$NINJA_BIN" -C "$WORK/build-virgl" vtest/virgl_test_server

cp -f "$WORK/build-virgl/vtest/virgl_test_server" "$OUT_DIR/virgl_test_server"
chmod 0755 "$OUT_DIR/virgl_test_server"

# Ensure HarmonyOS codesign is present
if [[ -x "$PROJECT_DIR/cli/apt-ohos" ]]; then
    "$PROJECT_DIR/cli/apt-ohos" sign "$OUT_DIR/virgl_test_server" 2>/dev/null || true
fi

echo "==> Built native HarmonyOS virgl_test_server:"
ls -lh "$OUT_DIR/virgl_test_server"
file "$OUT_DIR/virgl_test_server" || true
