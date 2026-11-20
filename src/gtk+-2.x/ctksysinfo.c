/*
 * nvidia-settings: A tool for configuring the NVIDIA X driver on Unix
 * and Linux systems.
 *
 * Extra System Information sections: Vulkan and OpenGL devices, gathered
 * by a child process (see gpu-probe.c), and AMD driver information.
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
#include <string.h>
#include <stdio.h>
#include <errno.h>
#include <signal.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/utsname.h>
#include <limits.h>
#if defined(__FreeBSD__)
# include <sys/sysctl.h>
#endif

#include <gtk/gtk.h>
#include <X11/Xlib.h>
#include <X11/extensions/Xrandr.h>

#include "msg.h"
#include "ctksysinfo.h"
#include "displaycfg.h"
#include "ctkutils.h"
#include "ctkhelp.h"
#include "amdgpu-sysfs.h"
#include "ctkamddisplay.h"
#include "gpu-probe.h"

/* Kill the GPU probe if it has not finished by then */
#define PROBE_TIMEOUT_SECONDS 5


/* ---- layout ------------------------------------------------------------- */

static void row(GtkWidget *table, gint *r, const gchar *name,
                const gchar *value)
{
    gtk_table_resize(GTK_TABLE(table), *r + 1, 2);
    add_table_row(table, (*r)++, 0, 0, name, 0, 0, value ? value : "Unknown");
}


/* ---- GPUs and their runtime power state --------------------------------- */

typedef struct {
    gchar *slot;         /* PCI slot, "0000:01:00.0" */
    guint vendor;
    gchar *driver;       /* kernel driver, or NULL */
    gchar *card;         /* DRM card, or NULL */
    gchar *name;         /* "GPU_N" */
    gboolean asleep;     /* runtime-suspended */
} PciGpu;


static void pcigpu_free(gpointer data)
{
    PciGpu *g = data;
    g_free(g->slot);
    g_free(g->driver);
    g_free(g->card);
    g_free(g->name);
    g_free(g);
}


/*
 * Kernel GPU drivers that Vulkan and EGL drivers use.  A GPU bound to
 * another driver (vfio-pci, a BMC's display driver) or to none is not
 * touched by the probe.
 */
static gboolean is_gpu_driver(const gchar *driver)
{
    static const gchar *drivers[] = {
        "amdgpu", "radeon", "i915", "xe", "nvidia", "nouveau",
    };
    guint i;

    for (i = 0; driver && i < G_N_ELEMENTS(drivers); i++) {
        if (strcmp(driver, drivers[i]) == 0) {
            return TRUE;
        }
    }
    return FALSE;
}


/*
 * The display controllers (PCI class 0x03).  A runtime-suspended GPU is not
 * queried: loading its driver would wake it up, which a PRIME render offload
 * GPU should not do just because this page is shown.
 */
static GList *enumerate_gpus(void)
{
    GDir *dir = g_dir_open("/sys/bus/pci/devices", 0, NULL);
    const gchar *e;
    GList *list = NULL;

    if (!dir) {
        return NULL;
    }
    while ((e = g_dir_read_name(dir))) {
        gchar *dev = g_build_filename("/sys/bus/pci/devices", e, NULL);
        gchar *power, *status, *link, *target;
        gint64 class, vendor;
        PciGpu *g;

        if (!amdgpu_read_int64(dev, "class", &class) ||
            (class >> 16) != 0x03) {
            g_free(dev);
            continue;
        }
        g = g_new0(PciGpu, 1);
        g->slot = g_strdup(e);
        g->vendor = amdgpu_read_int64(dev, "vendor", &vendor) ? vendor : 0;
        link = g_build_filename(dev, "driver", NULL);
        target = g_file_read_link(link, NULL);
        g->driver = target ? g_path_get_basename(target) : NULL;
        g_free(target);
        g_free(link);
        power = g_build_filename(dev, "power", NULL);
        status = amdgpu_read_string(power, "runtime_status");
        g->card = drm_card_for_pci_slot(g->slot);
        /* one a GPU driver or a DRM display driver drives: the probe could
         * open it (a vfio-pci or unbound device is nobody's to wake) */
        g->asleep = (is_gpu_driver(g->driver) || g->card) &&
                    g_strcmp0(status, "suspended") == 0;
        g_free(status);
        g_free(power);
        g->name = g->card ? drm_gpu_name(g->card)
                          : g_strdup_printf("PCI %s", g->slot);
        list = g_list_append(list, g);
        g_free(dev);
    }
    g_dir_close(dir);
    return list;
}


/* The sleeping GPUs' PCI slots: the probe is redone when this changes */
static gchar *sleep_state(GList *gpus)
{
    GString *s = g_string_new(NULL);

    for (; gpus; gpus = gpus->next) {
        PciGpu *g = gpus->data;
        if (g->asleep) {
            g_string_append_printf(s, "%s;", g->slot);
        }
    }
    return g_string_free(s, FALSE);
}


/* ---- probe results ------------------------------------------------------ */

typedef struct {
    gchar *gpu;          /* "GPU_0", or NULL when not a PCI device */
    gchar *name;         /* deviceName */
    gchar *api;          /* "1.4.312" */
    gchar *driver;       /* "NVIDIA 615.78.08", "radv Mesa 25.2.4" */
    gchar *driver_info;  /* raw driverInfo, may be NULL */
    gboolean radv;
    gchar *type;
    gboolean asleep;     /* runtime-suspended, not queried */
} VkDev;


static void vkdev_free(gpointer data)
{
    VkDev *d = data;
    g_free(d->gpu);
    g_free(d->name);
    g_free(d->api);
    g_free(d->driver);
    g_free(d->driver_info);
    g_free(d->type);
    g_free(d);
}


typedef struct {
    gchar *gpu;          /* "GPU_0", or NULL for a software device */
    gchar *renderer;     /* GL_RENDERER */
    gchar *version;      /* GL_VERSION */
    gchar *glsl;         /* GL_SHADING_LANGUAGE_VERSION */
    gboolean asleep;     /* runtime-suspended, not queried */
} GlDev;


static void gldev_free(gpointer data)
{
    GlDev *d = data;
    g_free(d->gpu);
    g_free(d->renderer);
    g_free(d->version);
    g_free(d->glsl);
    g_free(d);
}


typedef struct {
    gboolean ok;         /* the probe ran to the end */
    gchar *loader;       /* Vulkan loader version, NULL without a loader */
    gchar *vk_error;
    gchar *vk_skipped;   /* why the devices are not listed, or NULL */
    gboolean vk_ok;      /* the Vulkan part ran to the end */
    GList *vk_devices;   /* VkDev* */
    gboolean egl;        /* EGL device enumeration is available */
    gchar *egl_skipped;  /* why the devices are not listed, or NULL */
    GList *gl_devices;   /* GlDev* */
} ProbeResult;


static void probe_result_free(ProbeResult *r)
{
    if (!r) return;
    g_free(r->loader);
    g_free(r->vk_error);
    g_free(r->vk_skipped);
    g_free(r->egl_skipped);
    g_list_free_full(r->vk_devices, vkdev_free);
    g_list_free_full(r->gl_devices, gldev_free);
    g_free(r);
}


static gchar *field_value(const gchar *s)
{
    return (s && strcmp(s, "-") != 0) ? g_strdup(s) : NULL;
}


/* "GPU_N" for a PCI slot or DRM device file, NULL when there is none */
static gchar *gpu_for_slot(const gchar *slot)
{
    gchar *card = slot ? drm_card_for_pci_slot(slot) : NULL;
    gchar *name = card ? drm_gpu_name(card) : NULL;

    g_free(card);
    return name;
}

static gchar *gpu_for_file(const gchar *file)
{
    gchar *card, *name;

    if (!file) {
        return NULL;
    }
    card = g_path_get_basename(file);
    name = drm_gpu_name(card);
    g_free(card);
    return name;
}


/* Parse the probe's output; see gpu-probe.c for the format */
static ProbeResult *parse_probe_output(const gchar *out)
{
    ProbeResult *r = g_new0(ProbeResult, 1);
    gchar **lines = g_strsplit(out, "\n", -1);
    gint i;

    for (i = 0; lines[i]; i++) {
        gchar **f = g_strsplit(lines[i], "\t", -1);
        guint n = g_strv_length(f);

        if (n >= 2 && strcmp(f[0], "vk-loader") == 0) {
            g_free(r->loader);
            r->loader = g_strdup(f[1]);
        } else if (n >= 2 && strcmp(f[0], "vk-error") == 0) {
            g_free(r->vk_error);
            r->vk_error = g_strdup(f[1]);
        } else if (n >= 8 && strcmp(f[0], "vk") == 0) {
            VkDev *d = g_new0(VkDev, 1);
            gchar *slot = field_value(f[2]);
            d->api = g_strdup(f[1]);
            d->gpu = gpu_for_slot(slot);
            d->type = g_strdup(f[3]);
            d->radv = (strcmp(f[4], "1") == 0);
            d->name = g_strdup(f[5]);
            d->driver = g_strdup(f[6]);
            d->driver_info = field_value(f[7]);
            r->vk_devices = g_list_append(r->vk_devices, d);
            g_free(slot);
        } else if (n >= 1 && strcmp(f[0], "vk-skipped") == 0) {
            g_free(r->vk_skipped);
            r->vk_skipped = g_strdup(n >= 2 ? f[1] : "");
        } else if (n >= 1 && strcmp(f[0], "vk-end") == 0) {
            r->vk_ok = TRUE;
        } else if (n >= 1 && strcmp(f[0], "egl") == 0) {
            r->egl = TRUE;
        } else if (n >= 1 && strcmp(f[0], "egl-skipped") == 0) {
            g_free(r->egl_skipped);
            r->egl_skipped = g_strdup(n >= 2 ? f[1] : "");
        } else if (n >= 5 && strcmp(f[0], "gl") == 0) {
            GlDev *d = g_new0(GlDev, 1);
            gchar *file = field_value(f[1]);
            d->gpu = gpu_for_file(file);
            d->renderer = g_strdup(f[2]);
            d->version = g_strdup(f[3]);
            d->glsl = field_value(f[4]);
            r->gl_devices = g_list_append(r->gl_devices, d);
            g_free(file);
        } else if (n >= 1 && strcmp(f[0], "end") == 0) {
            r->ok = TRUE;
        }
        g_strfreev(f);
    }
    g_strfreev(lines);
    return r;
}


/* ---- probe environment -------------------------------------------------- */

/* Vulkan loader driver manifest globs for the GPU's kernel driver */
static const gchar *vulkan_icds(const PciGpu *g)
{
    static const struct { const gchar *kernel, *icds; } map[] = {
        { "nvidia",  "*nvidia*" },
        { "nouveau", "*nouveau*" },
        { "amdgpu",  "*radeon*,*amd*" },
        { "radeon",  "*radeon*,*amd*" },
        { "i915",    "*intel*" },
        { "xe",      "*intel*" },
    };
    guint i;

    for (i = 0; g->driver && i < G_N_ELEMENTS(map); i++) {
        if (strcmp(g->driver, map[i].kernel) == 0) {
            return map[i].icds;
        }
    }
    return NULL;
}


/* Whether every GPU served by the same drivers as 'g' is asleep */
static gboolean group_asleep(GList *gpus, const PciGpu *g,
                             gboolean (*same)(const PciGpu *, const PciGpu *))
{
    for (; gpus; gpus = gpus->next) {
        const PciGpu *o = gpus->data;
        if (same(o, g) && !o->asleep) {
            return FALSE;
        }
    }
    return TRUE;
}

static gboolean same_vulkan_icds(const PciGpu *a, const PciGpu *b)
{
    return g_strcmp0(vulkan_icds(a), vulkan_icds(b)) == 0;
}

static gboolean same_driver(const PciGpu *a, const PciGpu *b)
{
    return g_strcmp0(a->driver, b->driver) == 0;
}


static gint compare_strings(gconstpointer a, gconstpointer b)
{
    return strcmp(*(const gchar * const *) a, *(const gchar * const *) b);
}


/*
 * The glvnd EGL vendor manifests without the NVIDIA one, in glvnd's order,
 * as a value for __EGL_VENDOR_LIBRARY_FILENAMES; NULL if none is left.
 */
static gchar *egl_vendors_without_nvidia(void)
{
    const gchar *files = g_getenv("__EGL_VENDOR_LIBRARY_FILENAMES");
    const gchar *dirs = g_getenv("__EGL_VENDOR_LIBRARY_DIRS");
    GPtrArray *list = g_ptr_array_new_with_free_func(g_free);
    GString *ret = g_string_new(NULL);
    gchar **v;
    guint i;

    if (files && files[0]) {
        v = g_strsplit(files, ":", -1);
        for (i = 0; v[i]; i++) {
            if (v[i][0]) g_ptr_array_add(list, g_strdup(v[i]));
        }
        g_strfreev(v);
    } else {
        /* glvnd reads the directories in order, each sorted by name */
        v = g_strsplit((dirs && dirs[0]) ? dirs :
                       "/etc/glvnd/egl_vendor.d:/usr/share/glvnd/egl_vendor.d",
                       ":", -1);
        for (i = 0; v[i]; i++) {
            GDir *dir = v[i][0] ? g_dir_open(v[i], 0, NULL) : NULL;
            GPtrArray *names = g_ptr_array_new_with_free_func(g_free);
            const gchar *e;
            guint k;

            while (dir && (e = g_dir_read_name(dir))) {
                if (g_str_has_suffix(e, ".json")) {
                    g_ptr_array_add(names, g_strdup(e));
                }
            }
            g_ptr_array_sort(names, compare_strings);
            for (k = 0; k < names->len; k++) {
                g_ptr_array_add(list, g_build_filename(v[i],
                                                       names->pdata[k], NULL));
            }
            g_ptr_array_free(names, TRUE);
            if (dir) g_dir_close(dir);
        }
        g_strfreev(v);
    }

    for (i = 0; i < list->len; i++) {
        const gchar *path = list->pdata[i];
        gchar *data = NULL, *lower;
        gboolean nvidia;

        if (!g_file_get_contents(path, &data, NULL, NULL)) {
            continue;
        }
        lower = g_ascii_strdown(data, -1);
        nvidia = (strstr(lower, "libegl_nvidia") != NULL);
        g_free(lower);
        g_free(data);
        if (!nvidia) {
            if (ret->len) g_string_append_c(ret, ':');
            g_string_append(ret, path);
        }
    }
    g_ptr_array_free(list, TRUE);

    if (!ret->len) {
        g_string_free(ret, TRUE);
        return NULL;
    }
    return g_string_free(ret, FALSE);
}


/*
 * The probe's command line and environment: leave out the drivers of
 * sleeping GPUs where they serve no awake GPU, and skip a probe that would
 * still wake one.  Session-forced Vulkan layers are not loaded.
 */
static void probe_command(GList *gpus, GPtrArray *argv, gchar ***envp)
{
    gchar **env = g_get_environ();
    GString *vk_disable = g_string_new(g_environ_getenv(env,
                                           "VK_LOADER_DRIVERS_DISABLE"));
    gboolean no_vulkan = FALSE, no_egl = FALSE, no_egl_vendor = FALSE;
    gboolean drop_nvidia_egl = FALSE, vk_filtered = FALSE;
    GList *l;

    g_ptr_array_add(argv, g_strdup(GPU_PROBE_OPTION));

    for (l = gpus; l; l = l->next) {
        PciGpu *g = l->data;
        const gchar *icds;

        if (!g->asleep) {
            continue;
        }

        /* Vulkan: every driver is loaded and lists its devices */
        icds = vulkan_icds(g);
        if (!icds) {
            /* no known Vulkan driver opens this GPU */
        } else if (group_asleep(gpus, g, same_vulkan_icds)) {
            if (!strstr(vk_disable->str, icds)) {
                if (vk_disable->len) g_string_append_c(vk_disable, ',');
                g_string_append(vk_disable, icds);
            }
            vk_filtered = TRUE;
        } else {
            /* its driver also serves an awake GPU */
            no_vulkan = TRUE;
        }

        /* EGL: NVIDIA's EGL library wakes its GPUs when listing devices;
         * Mesa only opens a device when it is initialized */
        if (g_strcmp0(g->driver, "nvidia") == 0) {
            if (group_asleep(gpus, g, same_driver)) {
                drop_nvidia_egl = TRUE;
            } else {
                no_egl = TRUE;
            }
        }
    }

    if (drop_nvidia_egl && !no_egl) {
        gchar *vendors = egl_vendors_without_nvidia();
        if (vendors) {
            env = g_environ_setenv(env, "__EGL_VENDOR_LIBRARY_FILENAMES",
                                   vendors, TRUE);
            env = g_environ_unsetenv(env, "__EGL_VENDOR_LIBRARY_DIRS");
        } else {
            no_egl_vendor = TRUE;
        }
        g_free(vendors);
    }
    if (vk_disable->len) {
        env = g_environ_setenv(env, "VK_LOADER_DRIVERS_DISABLE",
                               vk_disable->str, TRUE);
    }
    env = g_environ_unsetenv(env, "VK_INSTANCE_LAYERS");
    env = g_environ_unsetenv(env, "VK_LOADER_LAYERS_ENABLE");

    if (no_vulkan) g_ptr_array_add(argv, g_strdup("--no-vulkan"));
    if (vk_filtered) g_ptr_array_add(argv, g_strdup("--vk-drivers-disabled"));
    if (no_egl) g_ptr_array_add(argv, g_strdup("--no-egl"));
    if (no_egl_vendor) g_ptr_array_add(argv, g_strdup("--no-egl-vendor"));
    /* sleeping GPUs' DRM devices are listed by EGL but not initialized */
    for (l = gpus; l; l = l->next) {
        PciGpu *g = l->data;
        if (g->asleep && g->card) {
            g_ptr_array_add(argv, g_strdup(g->card));
        }
    }
    g_ptr_array_add(argv, NULL);

    g_string_free(vk_disable, TRUE);
    *envp = env;
}


/*
 * GL_VERSION is "<version> <vendor-specific information>", e.g.
 * "4.6.0 NVIDIA 615.78.08" or "4.6 (Compatibility Profile) Mesa 26.2.6".
 * The version is implied by the GLSL version shown next to it, so return
 * just the driver part, with Mesa's profile after the driver name:
 * "NVIDIA 615.78.08", "Mesa 26.2.6 (Compatibility Profile)".
 */
static gchar *gl_driver_string(const gchar *version)
{
    const gchar *rest = strchr(version, ' ');

    if (!rest || !rest[1]) {
        return g_strdup_printf("OpenGL %s", version);
    }
    rest++;
    if (rest[0] == '(') {
        const gchar *close = strchr(rest, ')');
        if (close && close[1] == ' ' && close[2]) {
            gchar *profile = g_strndup(rest, close - rest + 1);
            gchar *ret = g_strdup_printf("%s %s", close + 2, profile);
            g_free(profile);
            return ret;
        }
    }
    return g_strdup(rest);
}


/* Sort by GPU_N; both VkDev and GlDev start with their "GPU_N" name. */
static gint compare_vkdev(gconstpointer a, gconstpointer b)
{
    const VkDev *x = a, *y = b;

    /* PCI GPUs first, in GPU_N order, then software devices */
    if (!x->gpu || !y->gpu) {
        return (x->gpu == NULL) - (y->gpu == NULL);
    }
    if (strlen(x->gpu) != strlen(y->gpu)) {
        return strlen(x->gpu) - strlen(y->gpu);
    }
    return strcmp(x->gpu, y->gpu);
}


/* "Mesa 25.2.4 (git-abc)" -> "Mesa 25.2.4" */
static gchar *mesa_version(GList *devices, GList *gl_devices)
{
    GList *l;
    const gchar *m = NULL, *end;

    /* Prefer RADV's version, then any Mesa OpenGL driver on a real GPU. */
    for (l = devices; l && !m; l = l->next) {
        VkDev *d = l->data;
        if (d->radv && d->driver_info) {
            m = strstr(d->driver_info, "Mesa");
        }
    }
    for (l = gl_devices; l && !m; l = l->next) {
        GlDev *d = l->data;
        if (d->gpu && d->version) {
            m = strstr(d->version, "Mesa ");
        }
    }
    if (!m) {
        return NULL;
    }
    end = strstr(m, " (");
    return end ? g_strndup(m, end - m) : g_strdup(m);
}


/* ---- AMD ---------------------------------------------------------------- */

/*
 * The amdgpu and radeon X drivers name their provider "<chip name> @ pci:<bus
 * id>": tell them apart by the kernel driver bound to that PCI device.
 */
static const char *provider_driver_from_bus_id(const char *name)
{
    const char *pci = strstr(name, " @ pci:");
    gchar *link, *target;
    const char *desc = NULL;

    if (!pci) {
        return NULL;
    }
    link = g_strdup_printf("/sys/bus/pci/devices/%s/driver",
                           pci + strlen(" @ pci:"));
    target = g_file_read_link(link, NULL);
    if (target) {
        gchar *driver = g_path_get_basename(target);

        if (strcmp(driver, "amdgpu") == 0) {
            desc = "xf86-video-amdgpu";
        } else if (strcmp(driver, "radeon") == 0) {
            desc = "xf86-video-ati (radeon)";
        }
        g_free(driver);
        g_free(target);
    }
    g_free(link);
    return desc;
}

static gchar *x_display_driver(void)
{
    Display *dpy = ctk_amd_display_get_xdisplay();
    Window root;
    XRRScreenResources *res;
    XRRProviderResources *pr;
    GString *s;
    int i, major = 0, minor = 0;

    if (!dpy) {
        return NULL;
    }
    XRRQueryVersion(dpy, &major, &minor);
    if (major < 1 || (major == 1 && minor < 4)) {
        return NULL;
    }
    root = DefaultRootWindow(dpy);
    res = XRRGetScreenResourcesCurrent(dpy, root);
    if (!res) return NULL;
    pr = XRRGetProviderResources(dpy, root);
    s = g_string_new(NULL);

    for (i = 0; pr && i < pr->nproviders; i++) {
        XRRProviderInfo *pi = XRRGetProviderInfo(dpy, res, pr->providers[i]);
        const gchar *desc = NULL;

        if (!pi) continue;
        if (!pi->name || g_ascii_strncasecmp(pi->name, "NVIDIA", 6) == 0) {
            XRRFreeProviderInfo(pi);
            continue;
        }
        if (strcmp(pi->name, "modesetting") == 0) {
            desc = "modesetting (generic KMS driver built into the X server)";
        } else if (g_ascii_strncasecmp(pi->name, "AMDGPU", 6) == 0) {
            desc = "xf86-video-amdgpu";
        } else if (g_ascii_strncasecmp(pi->name, "radeon", 6) == 0) {
            desc = "xf86-video-ati (radeon)";
        } else {
            desc = provider_driver_from_bus_id(pi->name);
        }
        if (s->len) g_string_append(s, ", ");
        if (desc) {
            g_string_append(s, desc);
        } else {
            g_string_append(s, pi->name);
        }
        XRRFreeProviderInfo(pi);
    }
    if (pr) XRRFreeProviderResources(pr);
    XRRFreeScreenResources(res);

    if (!s->len) {
        g_string_free(s, TRUE);
        return NULL;
    }
    return g_string_free(s, FALSE);
}


static void add_amd_section(GtkWidget *vbox, GList *amd_gpus,
                            GList *vk_devices, gboolean have_vulkan,
                            GList *gl_devices)
{
    GtkWidget *table = ctk_section_table_new(vbox, "AMD Driver Information");
    struct utsname uts;
    gchar *s, *mod, *mesa;
    gint r = 0;
    GList *l;

    mod = amdgpu_read_string("/sys/module/amdgpu", "version");
    if (uname(&uts) == 0) {
        s = mod ? g_strdup_printf("amdgpu %s (Linux %s)", mod, uts.release)
                : g_strdup_printf("amdgpu (Linux %s)", uts.release);
    } else {
        s = g_strdup("amdgpu");
    }
    row(table, &r, "Kernel Driver:", s);
    g_free(s);
    g_free(mod);

    if (dc_session_type() == DC_SESSION_WAYLAND) {
        const DcCompositor *comp = dc_compositor();
        if (comp && comp->process) {
            s = g_strdup_printf("Wayland (%s, %s)",
                                comp->desktop ? comp->desktop : "unknown",
                                comp->process);
        } else {
            s = g_strdup("Wayland");
        }
        row(table, &r, "Display Server:", s);
    } else {
        s = x_display_driver();
        row(table, &r, "X Display Driver:",
            s ? s : (ctk_amd_display_get_xdisplay() ? "Unknown"
                                                    : "None (not running on X11)"));
    }
    g_free(s);

    mesa = mesa_version(vk_devices, gl_devices);
    row(table, &r, "Mesa Version:", mesa ? mesa : "Unknown");
    g_free(mesa);

    for (l = amd_gpus; l; l = l->next) {
        AmdGpu *gpu = l->data;
        gchar *name = drm_gpu_name(gpu->card_name);
        gchar *vbios = amdgpu_read_string(gpu->device_path, "vbios_version");
        gchar *label = g_strdup_printf("%s VBIOS:", name);

        row(table, &r, label, vbios ? vbios : "Unknown");
        g_free(label);
        g_free(vbios);
        g_free(name);
    }
}


/* ---- entry points ------------------------------------------------------- */

/*
 * Whether the X display 'dpy' is on this machine: its connection is a local
 * (Unix domain) socket.  The probe looks at the local GPUs; for a remote
 * display (--ctrl-display, ssh -X) it would describe the wrong system.
 */
static gboolean display_is_local(Display *dpy)
{
    struct sockaddr_storage addr;
    socklen_t len = sizeof(addr);

    if (!dpy) {
        return TRUE;     /* no X: NVML or Wayland on this machine */
    }
    if (getsockname(ConnectionNumber(dpy), (struct sockaddr *) &addr,
                    &len) != 0) {
        return FALSE;
    }
    return addr.ss_family == AF_UNIX;
}


typedef struct {
    GtkWidget *box;         /* holds the sections */
    gboolean destroyed;     /* the page is gone; free when the probe ends */

    gchar *probed_state;    /* sleep_state() of the shown results */
    gboolean shown;         /* sections were added */

    /* running probe */
    GPid pid;
    gchar *state;           /* sleep_state() it was started for */
    GList *gpus;            /* PciGpu* it was started for */
    GString *out;
    gint out_fd;
    guint out_watch, child_watch, timeout;
    gboolean eof, exited, timed_out;
} SysinfoSections;


static void sysinfo_free(SysinfoSections *ss)
{
    g_free(ss->probed_state);
    g_free(ss->state);
    g_list_free_full(ss->gpus, pcigpu_free);
    if (ss->out) g_string_free(ss->out, TRUE);
    g_free(ss);
}


static void add_sections(SysinfoSections *ss, ProbeResult *pr, GList *gpus)
{
    GtkWidget *vbox = ss->box;
    GList *amd_gpus, *l;
    gboolean have_vulkan = pr->vk_ok && (pr->loader || pr->vk_skipped);
    gboolean have_gl = pr->ok && (pr->egl || pr->egl_skipped);
    const gchar *failed = ss->timed_out ?
        "Not available (the GPU query did not finish)" :
        "Not available (the GPU query failed)";

    ctk_empty_container(vbox);

    /* the sleeping GPUs are listed as such in both sections */
    for (l = gpus; l; l = l->next) {
        PciGpu *g = l->data;
        if (!g->asleep) {
            continue;
        }
        if (have_vulkan) {
            VkDev *v = g_new0(VkDev, 1);
            v->gpu = g_strdup(g->name);
            v->asleep = TRUE;
            pr->vk_devices = g_list_append(pr->vk_devices, v);
        }
        if (have_gl) {
            GlDev *d = g_new0(GlDev, 1);
            d->gpu = g_strdup(g->name);
            d->asleep = TRUE;
            pr->gl_devices = g_list_append(pr->gl_devices, d);
        }
    }
    pr->vk_devices = g_list_sort(pr->vk_devices, compare_vkdev);
    pr->gl_devices = g_list_sort(pr->gl_devices, compare_vkdev);

    if (!pr->vk_ok) {
        GtkWidget *table = ctk_section_table_new(vbox, "GPU Information");
        gint r = 0;

        row(table, &r, "Vulkan and OpenGL:", failed);
    }

    if (have_vulkan) {
        GtkWidget *table = ctk_section_table_new(vbox, "Vulkan Information");
        gint r = 0;

        if (pr->loader) {
            row(table, &r, "Vulkan Loader Version:", pr->loader);
        }
        if (g_strcmp0(pr->vk_skipped, "old-loader") == 0) {
            row(table, &r, "Vulkan Devices:", "Not listed while a GPU is "
                "asleep: this Vulkan loader cannot leave its driver out "
                "(VK_LOADER_DRIVERS_DISABLE needs loader 1.3.234 or newer), "
                "so listing the devices would wake it.");
        } else if (pr->vk_skipped) {
            row(table, &r, "Vulkan Devices:", "Not listed while a GPU is "
                "asleep whose Vulkan driver also serves an awake GPU "
                "(listing the devices would wake it).");
        } else if (pr->vk_error) {
            row(table, &r, "Vulkan Devices:", pr->vk_error);
        }
        for (l = pr->vk_devices; l; l = l->next) {
            VkDev *d = l->data;
            gchar *name = d->gpu ? g_strdup_printf("%s:", d->gpu)
                                 : g_strdup("Software:");
            gchar *value = d->asleep ? g_strdup("GPU is asleep") :
                g_strdup_printf("%s\nVulkan %s, %s, %s", d->name, d->api,
                                d->driver, d->type);
            row(table, &r, name, value);
            g_free(value);
            g_free(name);
        }
    }

    if (pr->vk_ok && !pr->ok) {
        /* the probe ended during the OpenGL part */
        GtkWidget *table = ctk_section_table_new(vbox, "OpenGL Information");
        gint r = 0;

        row(table, &r, "OpenGL Devices:", failed);
    }

    if (have_gl && pr->gl_devices) {
        GtkWidget *table = ctk_section_table_new(vbox, "OpenGL Information");
        gint r = 0;

        if (g_strcmp0(pr->egl_skipped, "no-vendor") == 0) {
            row(table, &r, "OpenGL Devices:", "Not listed while the NVIDIA GPU "
                "is asleep: there is no EGL library for the other GPUs, and "
                "listing the devices through NVIDIA's would wake it.");
        } else if (pr->egl_skipped) {
            row(table, &r, "OpenGL Devices:", "Not listed while an NVIDIA GPU "
                "is asleep and another one is awake (listing the devices "
                "would wake it).");
        }
        for (l = pr->gl_devices; l; l = l->next) {
            GlDev *d = l->data;
            gchar *name = d->gpu ? g_strdup_printf("%s:", d->gpu)
                                 : g_strdup("Software:");
            gchar *driver, *value;

            if (d->asleep) {
                row(table, &r, name, "GPU is asleep");
                g_free(name);
                continue;
            }
            driver = gl_driver_string(d->version);
            value = d->glsl ?
                g_strdup_printf("%s\n%s, GLSL %s", d->renderer, driver,
                                d->glsl) :
                g_strdup_printf("%s\n%s", d->renderer, driver);
            g_free(driver);
            row(table, &r, name, value);
            g_free(value);
            g_free(name);
        }
    }

    amd_gpus = amdgpu_enumerate();
    if (amd_gpus) {
        add_amd_section(vbox, amd_gpus, pr->vk_devices, have_vulkan,
                        pr->gl_devices);
    }
    amdgpu_free_list(amd_gpus);

    gtk_widget_show_all(vbox);
    ss->shown = TRUE;
}


/* Called as the probe's output, exit and timeout come in */
static void probe_finished(SysinfoSections *ss)
{
    ProbeResult *pr;
    gboolean pr_ok;

    if (!(ss->eof && ss->exited)) {
        return;
    }
    if (ss->timeout) {
        g_source_remove(ss->timeout);
        ss->timeout = 0;
    }

    if (ss->destroyed) {
        sysinfo_free(ss);
        return;
    }

    pr = parse_probe_output(ss->out->str);
    pr_ok = pr->ok;
    add_sections(ss, pr, ss->gpus);
    probe_result_free(pr);

    /* Query again on the next show if this one failed */
    g_free(ss->probed_state);
    ss->probed_state = pr_ok ? ss->state : NULL;
    if (!pr_ok) {
        g_free(ss->state);
    }
    ss->state = NULL;
    g_list_free_full(ss->gpus, pcigpu_free);
    ss->gpus = NULL;
    g_string_free(ss->out, TRUE);
    ss->out = NULL;
    ss->pid = 0;
}


/* Read what the probe wrote; FALSE at the end of its output */
static gboolean read_output(SysinfoSections *ss, gint fd)
{
    gchar buf[4096];
    ssize_t n;

    for (;;) {
        n = read(fd, buf, sizeof(buf));
        if (n > 0) {
            g_string_append_len(ss->out, buf, n);
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            return n < 0 && errno == EAGAIN;
        }
    }
}


static gboolean probe_output(GIOChannel *ch, GIOCondition cond, gpointer data)
{
    SysinfoSections *ss = data;

    if (read_output(ss, g_io_channel_unix_get_fd(ch))) {
        return TRUE;
    }
    ss->out_watch = 0;
    ss->eof = TRUE;
    probe_finished(ss);
    return FALSE;
}


static void probe_exited(GPid pid, gint status, gpointer data)
{
    SysinfoSections *ss = data;

    g_spawn_close_pid(pid);
    ss->child_watch = 0;
    ss->exited = TRUE;

    /* Everything the probe wrote is in the pipe now; don't wait for the
     * end of the output, which a process it started could hold open */
    if (ss->out_watch) {
        read_output(ss, ss->out_fd);
        g_source_remove(ss->out_watch);
        ss->out_watch = 0;
        ss->eof = TRUE;
    }
    probe_finished(ss);
}


static gboolean probe_timeout(gpointer data)
{
    SysinfoSections *ss = data;

    ss->timeout = 0;
    ss->timed_out = TRUE;
    /* the child watch fires once it is gone */
    if (!ss->exited) {
        kill(ss->pid, SIGKILL);
    }
    return FALSE;
}


/*
 * The nvidia-settings executable, which runs the probe; *search: look it up
 * in PATH.
 */
static gchar *probe_executable(void)
{
    /* Linux: the running executable, even if it was replaced on disk */
    if (g_file_test("/proc/self/exe", G_FILE_TEST_EXISTS)) {
        return g_strdup("/proc/self/exe");
    }
#if defined(__FreeBSD__)
    {
        int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PATHNAME, -1 };
        char path[PATH_MAX];
        size_t len = sizeof(path);

        if (sysctl(mib, 4, path, &len, NULL, 0) == 0 && len > 0) {
            return g_strdup(path);
        }
    }
#endif
    if (g_file_test("/proc/curproc/file", G_FILE_TEST_EXISTS)) {
        return g_strdup("/proc/curproc/file");
    }
    /* not one found in PATH: that may be another nvidia-settings */
    return NULL;
}


/*
 * Run the GPU probe in a child process (see gpu-probe.c), so that no GPU
 * driver or Vulkan layer is loaded into nvidia-settings and sleeping GPUs
 * stay asleep, and read its output without blocking the GUI.
 */
static void start_probe(SysinfoSections *ss, GList *gpus, gchar *state)
{
    GPtrArray *argv = g_ptr_array_new_with_free_func(g_free);
    gchar **envp = NULL;
    gint out_fd = -1;
    GIOChannel *ch;
    GError *err = NULL;
    GSpawnFlags flags = G_SPAWN_DO_NOT_REAP_CHILD | G_SPAWN_STDERR_TO_DEV_NULL;
    gchar *exe = probe_executable();
#if GLIB_CHECK_VERSION(2, 40, 0)
    flags |= G_SPAWN_CLOEXEC_PIPES;
#endif
    probe_command(gpus, argv, &envp);
    ss->gpus = gpus;
    ss->state = state;
    ss->out = g_string_new(NULL);
    ss->eof = ss->exited = ss->timed_out = FALSE;

    if (!exe) {
        g_set_error_literal(&err, G_SPAWN_ERROR, G_SPAWN_ERROR_NOENT,
                            "the running executable cannot be found");
    }
    g_ptr_array_insert(argv, 0, exe);
    if (!exe ||
        !g_spawn_async_with_pipes(NULL, (gchar **) argv->pdata, envp, flags,
                                  NULL, NULL, &ss->pid, NULL, &out_fd, NULL,
                                  &err)) {
        nv_warning_msg("Unable to query the GPUs for System Information: %s",
                       err->message);
        g_error_free(err);
        ss->pid = 0;
        ss->eof = ss->exited = TRUE;
        probe_finished(ss);
    } else {
        ss->out_fd = out_fd;
        ch = g_io_channel_unix_new(out_fd);
        g_io_channel_set_close_on_unref(ch, TRUE);
        g_io_channel_set_flags(ch, G_IO_FLAG_NONBLOCK, NULL);
        ss->out_watch = g_io_add_watch(ch, G_IO_IN | G_IO_HUP | G_IO_ERR,
                                       probe_output, ss);
        g_io_channel_unref(ch);
        ss->child_watch = g_child_watch_add(ss->pid, probe_exited, ss);
        ss->timeout = g_timeout_add_seconds(PROBE_TIMEOUT_SECONDS,
                                            probe_timeout, ss);
    }

    g_strfreev(envp);
    g_ptr_array_free(argv, TRUE);
}


/*
 * Query the GPUs when the page is shown rather than at startup, and again
 * only when a GPU went to sleep or woke up since.
 */
static void page_mapped(GtkWidget *page, gpointer data)
{
    SysinfoSections *ss = data;
    GList *gpus;
    gchar *state;

    if (ss->pid) {
        return;     /* a probe is running */
    }
    gpus = enumerate_gpus();
    state = sleep_state(gpus);
    if (ss->probed_state && strcmp(state, ss->probed_state) == 0) {
        g_list_free_full(gpus, pcigpu_free);
        g_free(state);
        return;
    }
    if (!ss->shown) {
        GtkWidget *table = ctk_section_table_new(ss->box, "GPU Information");
        gint r = 0;
        row(table, &r, "Vulkan and OpenGL:", "Querying the GPUs...");
        gtk_widget_show_all(ss->box);
    }
    start_probe(ss, gpus, state);
}


static void page_destroyed(GtkWidget *page, gpointer data)
{
    SysinfoSections *ss = data;

    if (!ss->pid) {
        sysinfo_free(ss);
        return;
    }
    /* let the running probe end; probe_finished() frees */
    ss->destroyed = TRUE;
    if (!ss->exited) {
        kill(ss->pid, SIGKILL);
    }
}


void ctk_sysinfo_add_sections(GtkWidget *page, GtkWidget *vbox,
                              Display *ctrl_dpy, gboolean *have_vulkan,
                              gboolean *have_gl, gboolean *have_amd)
{
    SysinfoSections *ss;
    GList *amd_gpus;

    *have_vulkan = *have_gl = *have_amd = FALSE;

    if (!display_is_local(ctrl_dpy)) {
        return;
    }

    /* whether the sections appear is only known once the probe ran; the
     * help describes them conditionally */
    *have_vulkan = *have_gl = TRUE;
    amd_gpus = amdgpu_enumerate();
    *have_amd = (amd_gpus != NULL);
    amdgpu_free_list(amd_gpus);

    ss = g_new0(SysinfoSections, 1);
#if GTK_CHECK_VERSION(3, 0, 0)
    ss->box = gtk_box_new(GTK_ORIENTATION_VERTICAL,
                          gtk_box_get_spacing(GTK_BOX(vbox)));
#else
    ss->box = gtk_vbox_new(FALSE, gtk_box_get_spacing(GTK_BOX(vbox)));
#endif
    gtk_box_pack_start(GTK_BOX(vbox), ss->box, FALSE, FALSE, 0);

    g_signal_connect(G_OBJECT(page), "map", G_CALLBACK(page_mapped), ss);
    g_signal_connect(G_OBJECT(page), "destroy", G_CALLBACK(page_destroyed),
                     ss);
}


void ctk_sysinfo_add_help(GtkTextBuffer *b, GtkTextIter *i,
                          gboolean have_vulkan, gboolean have_gl,
                          gboolean have_amd)
{
    if (have_vulkan || have_gl) {
        ctk_help_para(b, i, "When a Vulkan loader or EGL device enumeration "
                      "is available, this page lists the Vulkan and OpenGL "
                      "devices.  They are queried by a separate process "
                      "when the page is shown, and again only when a GPU "
                      "has gone to sleep or woken up since.  GPUs that are "
                      "asleep (runtime-suspended, as a PRIME render offload "
                      "GPU is while it is not used) are not queried, so "
                      "that showing this page does not wake them.");
        ctk_help_heading(b, i, "Vulkan Loader Version");
        ctk_help_para(b, i, "The highest Vulkan API version supported by the "
                      "installed Vulkan loader (libvulkan.so.1).");
        ctk_help_heading(b, i, "Vulkan Devices");
        ctk_help_para(b, i, "Each Vulkan device with the highest Vulkan API "
                      "version its driver supports, the driver name and "
                      "version, and the device type.  GPUs are labelled "
                      "GPU_N to match the GPU pages.  If nvidia-settings is "
                      "started with __VK_LAYER_NV_optimus=NVIDIA_only, only "
                      "the NVIDIA GPU is listed.");
        ctk_help_heading(b, i, "OpenGL Devices");
        ctk_help_para(b, i, "The OpenGL renderer, driver and GLSL version "
                      "of each GPU (the GLSL version matches the OpenGL "
                      "version: GLSL 4.60 is OpenGL 4.6).  Each GPU is "
                      "queried directly through the EGL device platform, so "
                      "this includes the PRIME render offload GPU, which "
                      "applications only use when they are offloaded to it.  "
                      "The version is that of a default (compatibility "
                      "profile) context.");
    }
    if (have_amd) {
        ctk_help_heading(b, i, "Kernel Driver");
        ctk_help_para(b, i, "The amdgpu kernel driver and the Linux kernel "
                      "it is part of.  An out-of-tree module (such as "
                      "amdgpu-dkms) also reports its module version.");
        ctk_help_heading(b, i, "X Display Driver");
        ctk_help_para(b, i, "The X driver that drives the AMD GPU's "
                      "displays, from its XRandR provider: the generic "
                      "modesetting driver or xf86-video-amdgpu.");
        ctk_help_heading(b, i, "Mesa Version");
        ctk_help_para(b, i, "The version of Mesa, which provides the "
                      "OpenGL (radeonsi) and Vulkan (RADV) drivers for AMD "
                      "GPUs, as reported by the RADV Vulkan driver.");
        ctk_help_heading(b, i, "VBIOS");
        ctk_help_para(b, i, "The video BIOS version of each AMD GPU.");
    }
}
