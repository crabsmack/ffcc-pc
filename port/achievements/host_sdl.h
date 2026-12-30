/* port/achievements/host_sdl.h - the notices the shared achievements.cpp shows,
 * for ffcc-pc: drawn with Aurora's ImGui
 * at each present, at the bottom of the picture (port/achievements/ach_port.cpp ffcc::ach::compose).
 * Never in a headless run's picture: nothing is queued unless the run is played. */
#pragma once

#include <stdint.h>

/* a notice of up to 3 lines for ms milliseconds, after the ones queued before it; a line too long for the
 * picture goes on below */
void host_notice(const char *const *lines, int n, int ms);
/* the same with an image at its left: w x h ARGB pixels (the badge, 32 x 32), or none (argb null) */
void host_notice_image(const char *const *lines, int n, int ms, const uint32_t *argb, int w, int h);
/* one short line for 2 s (a measured achievement's progress) */
void host_osd(const char *text);
