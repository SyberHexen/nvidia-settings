/*
 * nvidia-settings: A tool for configuring the NVIDIA X driver on Unix
 * and Linux systems.
 *
 * GPU probe run in a child process for the System Information page; see
 * gpu-probe.c.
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

#ifndef __GPU_PROBE_H__
#define __GPU_PROBE_H__

/* The internal command line option that runs the probe: it must be the
 * first argument */
#define GPU_PROBE_OPTION "--gpu-probe"

int gpu_probe_main(int argc, char **argv);

#endif /* __GPU_PROBE_H__ */
