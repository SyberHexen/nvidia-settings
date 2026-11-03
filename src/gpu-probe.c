/*
 * nvidia-settings: A tool for configuring the NVIDIA X driver on Unix
 * and Linux systems.
 *
 * GPU probe for the System Information page.  Listing the Vulkan devices
 * and creating OpenGL contexts loads every GPU driver (and Vulkan layer)
 * into the process and may wake runtime-suspended GPUs, so the GUI runs
 * this in a short-lived child process with an environment that leaves the
 * drivers of sleeping GPUs out:
 *
 *   nvidia-settings --gpu-probe [options] [cardN...]
 *
 *   --no-vulkan          don't list the Vulkan devices: a sleeping GPU's
 *                        Vulkan driver also serves an awake GPU
 *   --vk-drivers-disabled VK_LOADER_DRIVERS_DISABLE leaves out the drivers
 *                        of sleeping GPUs; older loaders ignore it, so
 *                        don't list the devices with those
 *   --no-egl             don't list the EGL devices: a sleeping NVIDIA GPU
 *                        shares NVIDIA's EGL library with an awake one
 *   --no-egl-vendor      don't list the EGL devices: there is no EGL vendor
 *                        library other than NVIDIA's
 *   cardN                the DRM cards of sleeping GPUs: listed by EGL,
 *                        but not initialized
 *
 * The results are written to stdout, one record per line, fields separated
 * by tabs:
 *
 *   vk-loader  <loader version>
 *   vk-skipped <reason: shared | old-loader>
 *   vk-error   <message>
 *   vk         <API version> <PCI slot|-> <type> <RADV 0|1> <name>
 *              <driver> <driver info|->
 *   vk-end     (the Vulkan part is complete)
 *   egl        (EGL device enumeration is available)
 *   egl-skipped <reason: shared | no-vendor>
 *   gl         <DRM device file|-> <renderer> <version> <GLSL version|->
 *   gl-asleep  <DRM device file>
 *   end
 *
 * Vulkan and EGL are loaded at runtime with dlopen(), so neither their
 * libraries nor their headers are required to build or run nvidia-settings.
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms and conditions of the GNU General Public License,
 * version 2, as published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE.  See the GNU General Public License for
 * more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses>.
 */

#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <dlfcn.h>

#if defined(__has_include)
# if __has_include(<vulkan/vulkan.h>)
#  define VK_NO_PROTOTYPES
#  include <vulkan/vulkan.h>
/* Vulkan 1.2.175 or newer: VK_API_VERSION_MAJOR() and the Vulkan 1.2
 * driver properties used below */
#  if defined(VK_API_VERSION_MAJOR) && defined(VK_HEADER_VERSION_COMPLETE)
#   define HAVE_VULKAN_HEADERS 1
#  endif
# endif
# if __has_include(<EGL/egl.h>) && __has_include(<EGL/eglext.h>)
#  define HAVE_EGL_HEADERS 1
#  define EGL_NO_PROTOTYPES
#  include <EGL/egl.h>
#  include <EGL/eglext.h>
# endif
#endif

#include "gpu-probe.h"


/* Print one field: tabs and newlines would break the record format */
static void field(const char *s)
{
    putchar('\t');
    if (!s || !s[0]) {
        putchar('-');
        return;
    }
    for (; *s; s++) {
        putchar((*s == '\t' || *s == '\n' || *s == '\r') ? ' ' : *s);
    }
}


/* ---- Vulkan ------------------------------------------------------------- */

#ifdef HAVE_VULKAN_HEADERS

static const char *device_type(VkPhysicalDeviceType t)
{
    switch (t) {
    case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: return "Integrated GPU";
    case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU:   return "Discrete GPU";
    case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU:    return "Virtual GPU";
    case VK_PHYSICAL_DEVICE_TYPE_CPU:            return "CPU (software)";
    default:                                     return "Other";
    }
}


static int has_extension(const VkExtensionProperties *exts, uint32_t n,
                         const char *name)
{
    uint32_t i;
    for (i = 0; i < n; i++) {
        if (strcmp(exts[i].extensionName, name) == 0) return 1;
    }
    return 0;
}


static void print_version(const char *tag, uint32_t v)
{
    printf("%s\t%u.%u.%u", tag, VK_API_VERSION_MAJOR(v),
           VK_API_VERSION_MINOR(v), VK_API_VERSION_PATCH(v));
}


/*
 * 'skip' is a vk-skipped reason, or NULL to list the devices.  'filtered':
 * the environment relies on VK_LOADER_DRIVERS_DISABLE (Vulkan loader
 * 1.3.234 or newer) to leave drivers out.
 */
static void probe_vulkan(const char *skip, int filtered)
{
    void *h;
    PFN_vkGetInstanceProcAddr gipa;
    PFN_vkEnumerateInstanceVersion enum_version;
    PFN_vkCreateInstance create_instance;
    PFN_vkDestroyInstance destroy_instance;
    PFN_vkEnumeratePhysicalDevices enum_devices;
    PFN_vkGetPhysicalDeviceProperties get_props;
    PFN_vkGetPhysicalDeviceProperties2 get_props2 = NULL;
    PFN_vkEnumerateDeviceExtensionProperties enum_exts;
    VkApplicationInfo app;
    VkInstanceCreateInfo ici;
    VkInstance instance;
    VkPhysicalDevice *pds;
    uint32_t version = VK_API_VERSION_1_0, n = 0, i;
    VkResult res;

    h = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!h) {
        return;
    }
    gipa = (PFN_vkGetInstanceProcAddr) dlsym(h, "vkGetInstanceProcAddr");
    if (!gipa) {
        return;
    }

    enum_version = (PFN_vkEnumerateInstanceVersion)
        gipa(NULL, "vkEnumerateInstanceVersion");
    if (enum_version) {
        enum_version(&version);
    }
    /* No driver has been loaded so far */
    print_version("vk-loader", version);
    putchar('\n');
    if (!skip && filtered && version < VK_MAKE_API_VERSION(0, 1, 3, 234)) {
        skip = "old-loader";
    }
    if (skip) {
        printf("vk-skipped\t%s\n", skip);
        return;
    }
    fflush(stdout);

    create_instance = (PFN_vkCreateInstance) gipa(NULL, "vkCreateInstance");
    if (!create_instance) {
        printf("vk-error\tThe Vulkan loader is unusable.\n");
        return;
    }

    memset(&app, 0, sizeof(app));
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "nvidia-settings";
    app.apiVersion = version;
    memset(&ici, 0, sizeof(ici));
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &app;

    res = create_instance(&ici, NULL, &instance);
    if (res != VK_SUCCESS) {
        printf("vk-error\tUnable to create a Vulkan instance (VkResult %d); "
               "no Vulkan driver may be installed.\n", (int) res);
        return;
    }

    destroy_instance = (PFN_vkDestroyInstance)
        gipa(instance, "vkDestroyInstance");
    enum_devices = (PFN_vkEnumeratePhysicalDevices)
        gipa(instance, "vkEnumeratePhysicalDevices");
    get_props = (PFN_vkGetPhysicalDeviceProperties)
        gipa(instance, "vkGetPhysicalDeviceProperties");
    enum_exts = (PFN_vkEnumerateDeviceExtensionProperties)
        gipa(instance, "vkEnumerateDeviceExtensionProperties");
    if (version >= VK_API_VERSION_1_1) {
        get_props2 = (PFN_vkGetPhysicalDeviceProperties2)
            gipa(instance, "vkGetPhysicalDeviceProperties2");
    }

    if (!enum_devices || !get_props || !enum_exts ||
        enum_devices(instance, &n, NULL) != VK_SUCCESS || n == 0) {
        printf("vk-error\tNo Vulkan devices were found.\n");
        if (destroy_instance) destroy_instance(instance, NULL);
        return;
    }

    pds = calloc(n, sizeof(*pds));
    if (!pds) {
        n = 0;
    } else {
        res = enum_devices(instance, &n, pds);
        if (res != VK_SUCCESS && res != VK_INCOMPLETE) {
            n = 0;
        }
    }

    for (i = 0; i < n; i++) {
        VkPhysicalDeviceProperties props;
        VkPhysicalDeviceDriverProperties drv;
        VkPhysicalDevicePCIBusInfoPropertiesEXT pci;
        VkExtensionProperties *exts = NULL;
        uint32_t next = 0;
        int have_driver, have_pci, got_driver = 0, got_pci = 0;
        char slot[32], driver[2 * VK_MAX_DRIVER_NAME_SIZE + 32];

        get_props(pds[i], &props);
        if (enum_exts(pds[i], NULL, &next, NULL) == VK_SUCCESS && next) {
            exts = calloc(next, sizeof(*exts));
            if (!exts ||
                enum_exts(pds[i], NULL, &next, exts) != VK_SUCCESS) {
                next = 0;
            }
        }

        have_driver = props.apiVersion >= VK_API_VERSION_1_2 ||
                      has_extension(exts, next, "VK_KHR_driver_properties");
        have_pci = has_extension(exts, next, "VK_EXT_pci_bus_info");
        memset(&drv, 0, sizeof(drv));
        memset(&pci, 0, sizeof(pci));

        if (get_props2 && props.apiVersion >= VK_API_VERSION_1_1 &&
            (have_driver || have_pci)) {
            VkPhysicalDeviceProperties2 p2;
            void **tail;

            memset(&p2, 0, sizeof(p2));
            p2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
            drv.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES;
            pci.sType =
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PCI_BUS_INFO_PROPERTIES_EXT;
            tail = &p2.pNext;
            if (have_driver) {
                *tail = &drv;
                tail = &drv.pNext;
            }
            if (have_pci) {
                *tail = &pci;
            }
            get_props2(pds[i], &p2);
            got_driver = have_driver && drv.driverName[0];
            got_pci = have_pci;
        }

        if (got_pci) {
            snprintf(slot, sizeof(slot), "%04x:%02x:%02x.%x",
                     pci.pciDomain, pci.pciBus, pci.pciDevice,
                     pci.pciFunction);
        } else {
            slot[0] = '\0';
        }
        if (got_driver) {
            snprintf(driver, sizeof(driver), "%s%s%s", drv.driverName,
                     drv.driverInfo[0] ? " " : "", drv.driverInfo);
        } else {
            snprintf(driver, sizeof(driver), "driver version 0x%08x",
                     props.driverVersion);
        }

        print_version("vk", props.apiVersion);
        field(slot);
        field(device_type(props.deviceType));
        field(got_driver && drv.driverID == VK_DRIVER_ID_MESA_RADV ?
              "1" : "0");
        field(props.deviceName);
        field(driver);
        field(got_driver ? drv.driverInfo : NULL);
        putchar('\n');

        free(exts);
    }

    free(pds);
    if (destroy_instance) destroy_instance(instance, NULL);
    /* Keep the loader mapped: some ICDs register atexit handlers. */
}

#else

static void probe_vulkan(const char *skip, int filtered)
{
    (void) skip;
    (void) filtered;
}

#endif


/* ---- OpenGL (EGL device platform) --------------------------------------- */

#ifdef HAVE_EGL_HEADERS

#define GL_RENDERER_                 0x1F01
#define GL_VERSION_                  0x1F02
#define GL_SHADING_LANGUAGE_VERSION_ 0x8B8C

typedef const unsigned char *(*GlGetStringFn)(unsigned int);


static int has_word(const char *list, const char *word)
{
    size_t len = strlen(word);
    const char *p = list;

    while (p && (p = strstr(p, word))) {
        if ((p == list || p[-1] == ' ') && (p[len] == ' ' || p[len] == '\0')) {
            return 1;
        }
        p += len;
    }
    return 0;
}


static const char *base_name(const char *path)
{
    const char *s = strrchr(path, '/');
    return s ? s + 1 : path;
}


/* Whether DRM device 'file' is in the list of sleeping cards */
static int skipped(const char *file, char **skip, int nskip)
{
    int i;

    for (i = 0; i < nskip; i++) {
        if (strcmp(base_name(file), skip[i]) == 0) {
            return 1;
        }
    }
    return 0;
}


/*
 * Create an OpenGL context on every EGL device and print its strings.  The
 * EGL device platform addresses each GPU directly, so this covers the render
 * offload GPU as well as the display GPU without any environment variables.
 * Devices in 'skip' (sleeping GPUs) are listed but not initialized.
 */
static void probe_opengl(char **skip, int nskip)
{
    void *h;
    PFNEGLGETPROCADDRESSPROC get_proc;
    PFNEGLQUERYDEVICESEXTPROC query_devices;
    PFNEGLQUERYDEVICESTRINGEXTPROC query_device_string;
    PFNEGLGETPLATFORMDISPLAYEXTPROC get_platform_display;
    PFNEGLINITIALIZEPROC initialize;
    PFNEGLTERMINATEPROC terminate;
    PFNEGLQUERYSTRINGPROC query_string;
    PFNEGLBINDAPIPROC bind_api;
    PFNEGLCHOOSECONFIGPROC choose_config;
    PFNEGLCREATECONTEXTPROC create_context;
    PFNEGLDESTROYCONTEXTPROC destroy_context;
    PFNEGLCREATEPBUFFERSURFACEPROC create_pbuffer;
    PFNEGLDESTROYSURFACEPROC destroy_surface;
    PFNEGLMAKECURRENTPROC make_current;
    PFNEGLRELEASETHREADPROC release_thread;
    GlGetStringFn get_string;
    const char *client_exts;
    EGLDeviceEXT *devs;
    EGLint n = 0, i;
    char **seen;
    int nseen = 0;

    h = dlopen("libEGL.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!h) {
        return;
    }
#define SYM(var, type, name) var = (type) dlsym(h, name)
    SYM(get_proc, PFNEGLGETPROCADDRESSPROC, "eglGetProcAddress");
    SYM(initialize, PFNEGLINITIALIZEPROC, "eglInitialize");
    SYM(terminate, PFNEGLTERMINATEPROC, "eglTerminate");
    SYM(query_string, PFNEGLQUERYSTRINGPROC, "eglQueryString");
    SYM(bind_api, PFNEGLBINDAPIPROC, "eglBindAPI");
    SYM(choose_config, PFNEGLCHOOSECONFIGPROC, "eglChooseConfig");
    SYM(create_context, PFNEGLCREATECONTEXTPROC, "eglCreateContext");
    SYM(destroy_context, PFNEGLDESTROYCONTEXTPROC, "eglDestroyContext");
    SYM(create_pbuffer, PFNEGLCREATEPBUFFERSURFACEPROC,
        "eglCreatePbufferSurface");
    SYM(destroy_surface, PFNEGLDESTROYSURFACEPROC, "eglDestroySurface");
    SYM(make_current, PFNEGLMAKECURRENTPROC, "eglMakeCurrent");
    SYM(release_thread, PFNEGLRELEASETHREADPROC, "eglReleaseThread");
#undef SYM
    if (!get_proc || !initialize || !terminate || !query_string ||
        !bind_api || !choose_config || !create_context || !destroy_context ||
        !create_pbuffer || !destroy_surface || !make_current) {
        return;
    }

    client_exts = query_string(EGL_NO_DISPLAY, EGL_EXTENSIONS);
    if (!client_exts || !has_word(client_exts, "EGL_EXT_device_enumeration") ||
        !has_word(client_exts, "EGL_EXT_platform_device")) {
        return;
    }
    query_devices = (PFNEGLQUERYDEVICESEXTPROC)
        get_proc("eglQueryDevicesEXT");
    query_device_string = (PFNEGLQUERYDEVICESTRINGEXTPROC)
        get_proc("eglQueryDeviceStringEXT");
    get_platform_display = (PFNEGLGETPLATFORMDISPLAYEXTPROC)
        get_proc("eglGetPlatformDisplayEXT");
    get_string = (GlGetStringFn) get_proc("glGetString");
    if (!query_devices || !query_device_string || !get_platform_display ||
        !get_string) {
        return;
    }
    if (!query_devices(0, NULL, &n) || n <= 0) {
        return;
    }
    devs = calloc(n, sizeof(*devs));
    seen = calloc(n, sizeof(*seen));
    if (!devs || !seen || !query_devices(n, devs, &n)) {
        n = 0;
    }
    printf("egl\n");

    for (i = 0; i < n; i++) {
        const char *dexts = query_device_string(devs[i], EGL_EXTENSIONS);
        const char *file = NULL, *key;
        EGLDisplay dpy;
        EGLint major, minor, nconf = 0;
        EGLConfig config = NULL;
        EGLContext ctx;
        EGLSurface surf = EGL_NO_SURFACE;
        int surfaceless, no_config, ok, k;
        const char *dpy_exts;
        static const EGLint pbuf_attrs[] = {
            EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE
        };
        EGLint conf_attrs[] = {
            EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT,
            EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
            EGL_NONE
        };

        if (dexts && has_word(dexts, "EGL_EXT_device_drm")) {
            file = query_device_string(devs[i], EGL_DRM_DEVICE_FILE_EXT);
        }
        if (!file &&
            (!dexts || !has_word(dexts, "EGL_MESA_device_software"))) {
            continue;   /* neither a DRM GPU nor a software renderer */
        }

        /* Several EGL vendors may expose the same GPU; keep the first one
         * that can create a context. */
        key = file ? file : "";
        for (k = 0; k < nseen; k++) {
            if (strcmp(seen[k], key) == 0) break;
        }
        if (k < nseen) {
            continue;
        }

        /* Initializing the display would wake a sleeping GPU */
        if (file && skipped(file, skip, nskip)) {
            seen[nseen++] = strdup(key);
            printf("gl-asleep");
            field(file);
            putchar('\n');
            continue;
        }

        dpy = get_platform_display(EGL_PLATFORM_DEVICE_EXT, devs[i], NULL);
        if (dpy == EGL_NO_DISPLAY || !initialize(dpy, &major, &minor)) {
            continue;
        }
        dpy_exts = query_string(dpy, EGL_EXTENSIONS);
        surfaceless = dpy_exts &&
                      has_word(dpy_exts, "EGL_KHR_surfaceless_context");
        /* Device displays usually have no configs at all; contexts need
         * EGL_KHR_no_config_context there. */
        no_config = surfaceless && dpy_exts &&
                    has_word(dpy_exts, "EGL_KHR_no_config_context");
        if (surfaceless) {
            conf_attrs[2] = EGL_NONE;   /* any surface type */
        }
        if (no_config) {
            config = EGL_NO_CONFIG_KHR;
            ok = 1;
        } else {
            ok = choose_config(dpy, conf_attrs, &config, 1, &nconf) &&
                 nconf > 0;
        }

        if (ok && bind_api(EGL_OPENGL_API) &&
            (ctx = create_context(dpy, config, EGL_NO_CONTEXT, NULL))
                != EGL_NO_CONTEXT) {

            if (!surfaceless) {
                surf = create_pbuffer(dpy, config, pbuf_attrs);
            }
            if ((surfaceless || surf != EGL_NO_SURFACE) &&
                make_current(dpy, surf, surf, ctx)) {
                const char *r = (const char *) get_string(GL_RENDERER_);
                const char *v = (const char *) get_string(GL_VERSION_);
                const char *g =
                    (const char *) get_string(GL_SHADING_LANGUAGE_VERSION_);

                if (r && v) {
                    char glsl[32] = "";

                    /* Keep only the version number: NVIDIA reports
                     * "4.60 NVIDIA", repeating the vendor that is already
                     * part of GL_VERSION. */
                    if (g) {
                        snprintf(glsl, sizeof(glsl), "%.*s",
                                 (int) strcspn(g, " "), g);
                    }
                    seen[nseen++] = strdup(key);
                    printf("gl");
                    field(file);
                    field(r);
                    field(v);
                    field(glsl);
                    putchar('\n');
                }
                make_current(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE,
                             EGL_NO_CONTEXT);
            }
            if (surf != EGL_NO_SURFACE) {
                destroy_surface(dpy, surf);
            }
            destroy_context(dpy, ctx);
        }
        terminate(dpy);
    }

    for (i = 0; i < nseen; i++) {
        free(seen[i]);
    }
    free(seen);
    free(devs);
    if (release_thread) {
        release_thread();
    }
    /* Keep libEGL mapped: vendor libraries may register atexit handlers. */
}

#else

static void probe_opengl(char **skip, int nskip)
{
    (void) skip;
    (void) nskip;
}

#endif


int gpu_probe_main(int argc, char **argv)
{
    const char *vk_skip = NULL, *egl_skip = NULL;
    int filtered = 0, i = 2;

    /* argv[1] is GPU_PROBE_OPTION */
    for (; i < argc && strncmp(argv[i], "--", 2) == 0; i++) {
        if (strcmp(argv[i], "--no-vulkan") == 0) {
            vk_skip = "shared";
        } else if (strcmp(argv[i], "--vk-drivers-disabled") == 0) {
            filtered = 1;
        } else if (strcmp(argv[i], "--no-egl") == 0) {
            egl_skip = "shared";
        } else if (strcmp(argv[i], "--no-egl-vendor") == 0) {
            egl_skip = "no-vendor";
        }
    }

    probe_vulkan(vk_skip, filtered);
    printf("vk-end\n");
    fflush(stdout);
    if (egl_skip) {
        printf("egl-skipped\t%s\n", egl_skip);
    } else {
        probe_opengl(argv + i, argc - i);
    }
    printf("end\n");
    fflush(stdout);
    return 0;
}
