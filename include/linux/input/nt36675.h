/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_INPUT_NT36675_H
#define _LINUX_INPUT_NT36675_H

struct drm_panel;

/*
 * The NT36675 is display and touch in one chip. Called by the touch half from
 * its panel_unpreparing callback: keep the chip powered and out of reset
 * through this unprepare, so that it can watch for a double tap.
 */
void nt36675_panel_keep_power(struct drm_panel *panel);

#endif
