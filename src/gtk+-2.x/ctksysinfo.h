/*
 * nvidia-settings: A tool for configuring the NVIDIA X driver on Unix
 * and Linux systems.
 *
 * Extra System Information sections: Vulkan devices and AMD driver
 * information.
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

#ifndef __CTK_SYSINFO_H__
#define __CTK_SYSINFO_H__

#include <gtk/gtk.h>
#include <X11/Xlib.h>

G_BEGIN_DECLS

/*
 * Add the "Vulkan Information", "OpenGL Information" and (when an amdgpu GPU
 * is present) "AMD Driver Information" sections to the System Information
 * page 'page', in 'vbox'.  The GPUs are queried by a child process when the
 * page is shown.  Nothing is added when 'ctrl_dpy' (the controlled X
 * display, or NULL) is on another machine.  Sets each *have_* flag to
 * whether its section may appear.
 */
void ctk_sysinfo_add_sections(GtkWidget *page, GtkWidget *vbox,
                              Display *ctrl_dpy, gboolean *have_vulkan,
                              gboolean *have_gl, gboolean *have_amd);

void ctk_sysinfo_add_help(GtkTextBuffer *b, GtkTextIter *i,
                          gboolean have_vulkan, gboolean have_gl,
                          gboolean have_amd);

G_END_DECLS

#endif /* __CTK_SYSINFO_H__ */
