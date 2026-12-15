/*
 * upstream_gaps.cpp - symbols upstream's shared code uses even when the feature that defines them
 * is switched off. Upstream's Unix build doesn't link with these options off (it ships with them
 * on); each is worth reporting upstream. When upstream defines one in an always-built file, the
 * link fails on a duplicate symbol: delete it here.
 */
#include "sysconfig.h"
#include "sysdeps.h"

#ifndef AVIOUTPUT
/* statusline.cpp, statusbar_get_state(); defined in od-unix/avioutput.cpp. */
int avioutput_requested;
#endif

#ifndef A2065
/* qemuvga/ne2000.cpp (always built); defined in a2065.cpp (WITH_SLIRP). */
int log_a2065;
#endif
