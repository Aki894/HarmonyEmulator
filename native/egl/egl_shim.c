#define _GNU_SOURCE
#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef int32_t EGLint;
typedef unsigned int EGLBoolean;
typedef unsigned int EGLenum;
typedef void *EGLDisplay;
typedef void *EGLConfig;
typedef void *EGLContext;
typedef void *EGLSurface;
typedef void *EGLClientBuffer;
typedef void *EGLImage;
typedef void *EGLSync;
typedef void *EGLNativeDisplayType;
typedef void *EGLNativeWindowType;
typedef void *EGLNativePixmapType;
typedef void (*__eglMustCastToProperFunctionPointerType)(void);
typedef intptr_t EGLAttrib;
typedef uint64_t EGLTime;

#define EGL_NO_CONTEXT ((EGLContext)0)
#define EGL_NONE 0x3038
#define EGL_BAD_ATTRIBUTE 0x3004
#define EGL_CONTEXT_MAJOR_VERSION 0x3098
#define EGL_CONTEXT_CLIENT_VERSION 0x3098
#define EGL_CONTEXT_MINOR_VERSION 0x30FB

static pthread_once_t g_once = PTHREAD_ONCE_INIT;
static void *g_real = NULL;

static EGLBoolean (*p_eglBindAPI)(EGLenum);
static EGLBoolean (*p_eglBindTexImage)(EGLDisplay, EGLSurface, EGLint);
static EGLBoolean (*p_eglChooseConfig)(EGLDisplay, const EGLint *, EGLConfig *, EGLint, EGLint *);
static EGLint (*p_eglClientWaitSync)(EGLDisplay, EGLSync, EGLint, EGLTime);
static EGLBoolean (*p_eglCopyBuffers)(EGLDisplay, EGLSurface, EGLNativePixmapType);
static EGLContext (*p_eglCreateContext)(EGLDisplay, EGLConfig, EGLContext, const EGLint *);
static EGLImage (*p_eglCreateImage)(EGLDisplay, EGLContext, EGLenum, EGLClientBuffer, const EGLAttrib *);
static EGLSurface (*p_eglCreatePbufferFromClientBuffer)(EGLDisplay, EGLenum, EGLClientBuffer, EGLConfig, const EGLint *);
static EGLSurface (*p_eglCreatePbufferSurface)(EGLDisplay, EGLConfig, const EGLint *);
static EGLSurface (*p_eglCreatePixmapSurface)(EGLDisplay, EGLConfig, EGLNativePixmapType, const EGLint *);
static EGLSurface (*p_eglCreatePlatformPixmapSurface)(EGLDisplay, EGLConfig, void *, const EGLAttrib *);
static EGLSurface (*p_eglCreatePlatformWindowSurface)(EGLDisplay, EGLConfig, void *, const EGLAttrib *);
static EGLSync (*p_eglCreateSync)(EGLDisplay, EGLenum, const EGLAttrib *);
static EGLSurface (*p_eglCreateWindowSurface)(EGLDisplay, EGLConfig, EGLNativeWindowType, const EGLint *);
static EGLBoolean (*p_eglDestroyContext)(EGLDisplay, EGLContext);
static EGLBoolean (*p_eglDestroyImage)(EGLDisplay, EGLImage);
static EGLBoolean (*p_eglDestroySurface)(EGLDisplay, EGLSurface);
static EGLBoolean (*p_eglDestroySync)(EGLDisplay, EGLSync);
static EGLBoolean (*p_eglGetConfigAttrib)(EGLDisplay, EGLConfig, EGLint, EGLint *);
static EGLBoolean (*p_eglGetConfigs)(EGLDisplay, EGLConfig *, EGLint, EGLint *);
static EGLContext (*p_eglGetCurrentContext)(void);
static EGLDisplay (*p_eglGetCurrentDisplay)(void);
static EGLSurface (*p_eglGetCurrentSurface)(EGLint);
static EGLDisplay (*p_eglGetDisplay)(EGLNativeDisplayType);
static EGLint (*p_eglGetError)(void);
static EGLDisplay (*p_eglGetPlatformDisplay)(EGLenum, void *, const EGLAttrib *);
static __eglMustCastToProperFunctionPointerType (*p_eglGetProcAddress)(const char *);
static EGLBoolean (*p_eglGetSyncAttrib)(EGLDisplay, EGLSync, EGLint, EGLAttrib *);
static EGLBoolean (*p_eglInitialize)(EGLDisplay, EGLint *, EGLint *);
static EGLBoolean (*p_eglMakeCurrent)(EGLDisplay, EGLSurface, EGLSurface, EGLContext);
static EGLenum (*p_eglQueryAPI)(void);
static EGLBoolean (*p_eglQueryContext)(EGLDisplay, EGLContext, EGLint, EGLint *);
static const char *(*p_eglQueryString)(EGLDisplay, EGLint);
static EGLBoolean (*p_eglQuerySurface)(EGLDisplay, EGLSurface, EGLint, EGLint *);
static EGLBoolean (*p_eglReleaseTexImage)(EGLDisplay, EGLSurface, EGLint);
static EGLBoolean (*p_eglReleaseThread)(void);
static EGLBoolean (*p_eglSurfaceAttrib)(EGLDisplay, EGLSurface, EGLint, EGLint);
static EGLBoolean (*p_eglSwapBuffers)(EGLDisplay, EGLSurface);
static EGLBoolean (*p_eglSwapInterval)(EGLDisplay, EGLint);
static EGLBoolean (*p_eglTerminate)(EGLDisplay);
static EGLBoolean (*p_eglWaitClient)(void);
static EGLBoolean (*p_eglWaitGL)(void);
static EGLBoolean (*p_eglWaitNative)(EGLint);
static EGLBoolean (*p_eglWaitSync)(EGLDisplay, EGLSync, EGLint);
static int (*p_MesaGLInteropEGLExportObject)(EGLDisplay, EGLContext, void *, void *);
static int (*p_MesaGLInteropEGLQueryDeviceInfo)(EGLDisplay, EGLContext, void *);

#define LOAD(sym) p_##sym = dlsym(g_real, #sym)

static void init_real_egl(void) {
    /* Load the original Mesa libEGL_impl.so placed in /system/lib64/ (writable overlay) */
    g_real = dlopen("/system/lib64/libEGL_mesa_qemu.so", RTLD_NOW | RTLD_GLOBAL);
    if (!g_real) {
        g_real = dlopen("/data/local/tmp/libEGL_mesa_qemu.so", RTLD_NOW | RTLD_GLOBAL);
    }
    if (!g_real) {
        g_real = dlopen("libEGL_mesa_qemu.so", RTLD_NOW | RTLD_GLOBAL);
    }
    if (!g_real) {
        fprintf(stderr, "egl_shim: FATAL dlopen libEGL_mesa_qemu.so failed: %s\n", dlerror());
        return;
    }
    LOAD(eglBindAPI);
    LOAD(eglBindTexImage);
    LOAD(eglChooseConfig);
    LOAD(eglClientWaitSync);
    LOAD(eglCopyBuffers);
    LOAD(eglCreateContext);
    LOAD(eglCreateImage);
    LOAD(eglCreatePbufferFromClientBuffer);
    LOAD(eglCreatePbufferSurface);
    LOAD(eglCreatePixmapSurface);
    LOAD(eglCreatePlatformPixmapSurface);
    LOAD(eglCreatePlatformWindowSurface);
    LOAD(eglCreateSync);
    LOAD(eglCreateWindowSurface);
    LOAD(eglDestroyContext);
    LOAD(eglDestroyImage);
    LOAD(eglDestroySurface);
    LOAD(eglDestroySync);
    LOAD(eglGetConfigAttrib);
    LOAD(eglGetConfigs);
    LOAD(eglGetCurrentContext);
    LOAD(eglGetCurrentDisplay);
    LOAD(eglGetCurrentSurface);
    LOAD(eglGetDisplay);
    LOAD(eglGetError);
    LOAD(eglGetPlatformDisplay);
    LOAD(eglGetProcAddress);
    LOAD(eglGetSyncAttrib);
    LOAD(eglInitialize);
    LOAD(eglMakeCurrent);
    LOAD(eglQueryAPI);
    LOAD(eglQueryContext);
    LOAD(eglQueryString);
    LOAD(eglQuerySurface);
    LOAD(eglReleaseTexImage);
    LOAD(eglReleaseThread);
    LOAD(eglSurfaceAttrib);
    LOAD(eglSwapBuffers);
    LOAD(eglSwapInterval);
    LOAD(eglTerminate);
    LOAD(eglWaitClient);
    LOAD(eglWaitGL);
    LOAD(eglWaitNative);
    LOAD(eglWaitSync);
    LOAD(MesaGLInteropEGLExportObject);
    LOAD(MesaGLInteropEGLQueryDeviceInfo);
}

static void ensure_init(void) {
    pthread_once(&g_once, init_real_egl);
}

__attribute__((visibility("default")))
EGLContext eglCreateContext(EGLDisplay dpy, EGLConfig config, EGLContext share_context, const EGLint *attrib_list) {
    ensure_init();
    if (!p_eglCreateContext) return EGL_NO_CONTEXT;

    EGLContext ctx = p_eglCreateContext(dpy, config, share_context, attrib_list);
    if (ctx != EGL_NO_CONTEXT) {
        return ctx;
    }

    EGLint err = p_eglGetError ? p_eglGetError() : 0;
    if (err != EGL_BAD_ATTRIBUTE) {
        return EGL_NO_CONTEXT;
    }

    /* Filter to only core version attributes and retry. */
    if (attrib_list) {
        EGLint filtered[16];
        int out = 0;
        for (int i = 0; attrib_list[i] != EGL_NONE && out < 12; i += 2) {
            EGLint k = attrib_list[i];
            EGLint v = attrib_list[i + 1];
            if (k == EGL_CONTEXT_MAJOR_VERSION || k == EGL_CONTEXT_MINOR_VERSION) {
                filtered[out++] = k;
                filtered[out++] = v;
            }
        }
        filtered[out] = EGL_NONE;
        ctx = p_eglCreateContext(dpy, config, share_context, filtered);
        if (ctx != EGL_NO_CONTEXT) return ctx;
    }

    /* Fallback to GLES 3.0, then GLES 2.0 */
    const EGLint gles3[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
    ctx = p_eglCreateContext(dpy, config, share_context, gles3);
    if (ctx != EGL_NO_CONTEXT) return ctx;

    const EGLint gles2[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
    ctx = p_eglCreateContext(dpy, config, share_context, gles2);
    if (ctx != EGL_NO_CONTEXT) return ctx;

    const EGLint empty[] = { EGL_NONE };
    return p_eglCreateContext(dpy, config, share_context, empty);
}

__attribute__((visibility("default")))
__eglMustCastToProperFunctionPointerType eglGetProcAddress(const char *procname) {
    ensure_init();
    if (procname && strcmp(procname, "eglCreateContext") == 0) {
        return (__eglMustCastToProperFunctionPointerType)eglCreateContext;
    }
    return p_eglGetProcAddress ? p_eglGetProcAddress(procname) : NULL;
}

#define FWD(ret, name, proto, args, fallback) \
    __attribute__((visibility("default"))) ret name proto { ensure_init(); return p_##name ? p_##name args : (fallback); }

FWD(EGLBoolean, eglBindAPI, (EGLenum api), (api), 0)
FWD(EGLBoolean, eglBindTexImage, (EGLDisplay d, EGLSurface s, EGLint b), (d, s, b), 0)
FWD(EGLBoolean, eglChooseConfig, (EGLDisplay d, const EGLint *a, EGLConfig *c, EGLint sz, EGLint *n), (d, a, c, sz, n), 0)
FWD(EGLint, eglClientWaitSync, (EGLDisplay d, EGLSync s, EGLint f, EGLTime t), (d, s, f, t), 0)
FWD(EGLBoolean, eglCopyBuffers, (EGLDisplay d, EGLSurface s, EGLNativePixmapType t), (d, s, t), 0)
FWD(EGLImage, eglCreateImage, (EGLDisplay d, EGLContext c, EGLenum t, EGLClientBuffer b, const EGLAttrib *a), (d, c, t, b, a), NULL)
FWD(EGLSurface, eglCreatePbufferFromClientBuffer, (EGLDisplay d, EGLenum bt, EGLClientBuffer b, EGLConfig c, const EGLint *a), (d, bt, b, c, a), NULL)
FWD(EGLSurface, eglCreatePbufferSurface, (EGLDisplay d, EGLConfig c, const EGLint *a), (d, c, a), NULL)
FWD(EGLSurface, eglCreatePixmapSurface, (EGLDisplay d, EGLConfig c, EGLNativePixmapType p, const EGLint *a), (d, c, p, a), NULL)
FWD(EGLSurface, eglCreatePlatformPixmapSurface, (EGLDisplay d, EGLConfig c, void *p, const EGLAttrib *a), (d, c, p, a), NULL)
FWD(EGLSurface, eglCreatePlatformWindowSurface, (EGLDisplay d, EGLConfig c, void *w, const EGLAttrib *a), (d, c, w, a), NULL)
FWD(EGLSync, eglCreateSync, (EGLDisplay d, EGLenum t, const EGLAttrib *a), (d, t, a), NULL)
FWD(EGLSurface, eglCreateWindowSurface, (EGLDisplay d, EGLConfig c, EGLNativeWindowType w, const EGLint *a), (d, c, w, a), NULL)
FWD(EGLBoolean, eglDestroyContext, (EGLDisplay d, EGLContext c), (d, c), 0)
FWD(EGLBoolean, eglDestroyImage, (EGLDisplay d, EGLImage i), (d, i), 0)
FWD(EGLBoolean, eglDestroySurface, (EGLDisplay d, EGLSurface s), (d, s), 0)
FWD(EGLBoolean, eglDestroySync, (EGLDisplay d, EGLSync s), (d, s), 0)
FWD(EGLBoolean, eglGetConfigAttrib, (EGLDisplay d, EGLConfig c, EGLint a, EGLint *v), (d, c, a, v), 0)
FWD(EGLBoolean, eglGetConfigs, (EGLDisplay d, EGLConfig *c, EGLint sz, EGLint *n), (d, c, sz, n), 0)
FWD(EGLContext, eglGetCurrentContext, (void), (), NULL)
FWD(EGLDisplay, eglGetCurrentDisplay, (void), (), NULL)
FWD(EGLSurface, eglGetCurrentSurface, (EGLint r), (r), NULL)
FWD(EGLDisplay, eglGetDisplay, (EGLNativeDisplayType id), (id), NULL)
FWD(EGLint, eglGetError, (void), (), 0x3001)
FWD(EGLDisplay, eglGetPlatformDisplay, (EGLenum p, void *n, const EGLAttrib *a), (p, n, a), NULL)
FWD(EGLBoolean, eglGetSyncAttrib, (EGLDisplay d, EGLSync s, EGLint a, EGLAttrib *v), (d, s, a, v), 0)
FWD(EGLBoolean, eglInitialize, (EGLDisplay d, EGLint *maj, EGLint *min), (d, maj, min), 0)
FWD(EGLBoolean, eglMakeCurrent, (EGLDisplay d, EGLSurface dr, EGLSurface rd, EGLContext c), (d, dr, rd, c), 0)
FWD(EGLenum, eglQueryAPI, (void), (), 0)
FWD(EGLBoolean, eglQueryContext, (EGLDisplay d, EGLContext c, EGLint a, EGLint *v), (d, c, a, v), 0)
FWD(const char *, eglQueryString, (EGLDisplay d, EGLint n), (d, n), NULL)
FWD(EGLBoolean, eglQuerySurface, (EGLDisplay d, EGLSurface s, EGLint a, EGLint *v), (d, s, a, v), 0)
FWD(EGLBoolean, eglReleaseTexImage, (EGLDisplay d, EGLSurface s, EGLint b), (d, s, b), 0)
FWD(EGLBoolean, eglReleaseThread, (void), (), 0)
FWD(EGLBoolean, eglSurfaceAttrib, (EGLDisplay d, EGLSurface s, EGLint a, EGLint v), (d, s, a, v), 0)
FWD(EGLBoolean, eglSwapBuffers, (EGLDisplay d, EGLSurface s), (d, s), 0)
FWD(EGLBoolean, eglSwapInterval, (EGLDisplay d, EGLint i), (d, i), 0)
FWD(EGLBoolean, eglTerminate, (EGLDisplay d), (d), 0)
FWD(EGLBoolean, eglWaitClient, (void), (), 0)
FWD(EGLBoolean, eglWaitGL, (void), (), 0)
FWD(EGLBoolean, eglWaitNative, (EGLint e), (e), 0)
FWD(EGLBoolean, eglWaitSync, (EGLDisplay d, EGLSync s, EGLint f), (d, s, f), 0)
FWD(int, MesaGLInteropEGLExportObject, (EGLDisplay d, EGLContext c, void *i, void *o), (d, c, i, o), -1)
FWD(int, MesaGLInteropEGLQueryDeviceInfo, (EGLDisplay d, EGLContext c, void *o), (d, c, o), -1)
