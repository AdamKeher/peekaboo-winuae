/*
 * picture.cpp - the picture as PuAE shows it (night run part D, Q5).
 *
 * PuAE (libretro-uae's libretro/libretro-core.c) hands libretro a window of its drawing: a
 * canvas 360 lores pixels wide at each resolution (720 hires, 1440 super-hires) and 287 lines
 * tall (PAL; NTSC 242; twice that line-doubled), from lores pixel 109 of line 26 (NTSC 21),
 * cropped (puae_crop, puae_crop_mode) and centred on what the frame drew (puae_horizontal_pos,
 * puae_vertical_pos, with puae_crop_delay's hysteresis), its resolution and line mode following
 * the screen when they are auto (puae_video_resolution, puae_video_vresolution).
 *
 * This is that logic, ported from update_audiovideo(), retro_update_av_info(),
 * update_video_center_vertical/_horizontal() and update_vresolution(), with PuAE's names, fed
 * from WinUAE's per-frame totals instead of PuAE's (unlockscr() in libretro-glue.c). Left out:
 * the productivity modes (doublescan, over 70 Hz), the fake NTSC of a PAL machine at 56-60 Hz,
 * the aspect override (puae_video_aspect), the statusbar, the game hacks that read PuAE's own
 * DIW words (North & South, Chase HQ, Test Drive, Toki, Walker, AfterBurner, Super Skidmarks),
 * and auto-lores / auto-superhires (the host offers neither). An RTG screen isn't cropped.
 */
#include "sysconfig.h"
#include "sysdeps.h"

#include "options.h"
#include "custom.h"

#include "peekaboo_core.h"
#include "layer.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <string>

// WinUAE's per-frame totals (custom.cpp, drawing.cpp), reset after each frame is shown.
extern int plffirstline_total, plflastline_total;
extern int diwfirstword_total, diwlastword_total;
extern int interlace_seen;
extern int detected_screen_resolution;
// custom.cpp's Peekaboo block: BPLCON0 as the chipset has it.
uae_u16 peekaboo_custom_bplcon0(void);

namespace {

constexpr int PUAE_VIDEO_PAL = 0x01;
constexpr int PUAE_VIDEO_NTSC = 0x02;
constexpr int PUAE_VIDEO_HIRES = 0x04;
constexpr int PUAE_VIDEO_SUPERHIRES = 0x08;
constexpr int PUAE_VIDEO_DOUBLELINE = 0x20;
constexpr int PUAE_VIDEO_WIDTH = 720;
constexpr int PUAE_VIDEO_HEIGHT_PAL = 574;
constexpr int PUAE_VIDEO_HEIGHT_NTSC = 484;
constexpr int MAX_STOP = 30000;
constexpr int PAL_KS2_CROP_SAFE_FIRST_LINE = 99;
constexpr int PAL_KS2_CROP_SAFE_LAST_LINE = 244;
constexpr int NTSC_KS2_CROP_SAFE_FIRST_LINE = 71;
constexpr int NTSC_KS2_CROP_SAFE_LAST_LINE = 216;
// VBLANK_ENDLINE_PAL / _NTSC (custom.h, 26 / 21) are PuAE's puae_minfirstline.
constexpr int retro_max_diwlastword_hires = 938;

enum { CROP_NONE, CROP_MINIMUM, CROP_SMALLER, CROP_SMALL, CROP_MEDIUM, CROP_LARGE, CROP_LARGER,
       CROP_MAXIMUM, CROP_AUTO };
enum { CROP_MODE_BOTH, CROP_MODE_VERTICAL, CROP_MODE_HORIZONTAL, CROP_MODE_16_9, CROP_MODE_16_10,
       CROP_MODE_4_3, CROP_MODE_5_4 };

// The options, as the host gives them (peekaboo.picture.*: PuAE's values).
struct Options
{
    int crop_id = CROP_NONE;
    int crop_mode_id = CROP_MODE_BOTH;
    bool crop_delay = true;
    bool vertical_auto = true;
    int vertical = 0;
    bool horizontal_auto = true;
    int horizontal = 0; // PuAE's opt_horizontal_offset: the option's value negated
    bool resolution_auto = true;
    int resolution = RES_HIRES; // when not auto
    bool vresolution_auto = true;
    bool vresolution_double = false; // when not auto
};

Options g_opt;
bool g_opt_changed = true; // the options changed: PuAE's update_variables() runs again

// PuAE's state, its names.
int video_config = PUAE_VIDEO_PAL | PUAE_VIDEO_HIRES;
int video_config_geometry = video_config;
int retrow = 720, retroh = 287;
int retrow_crop = 720, retroh_crop = 287;
int retrox_crop = 0, retroy_crop = 0;
int defaultw = 720, defaulth = 287;
int retrow_max = 720, retroh_max = 574;
int width_multiplier = 2;
int retro_max_diwlastword = retro_max_diwlastword_hires;
int visible_left_border = 218;
int thisframe_y_adjust = VBLANK_ENDLINE_PAL;
int thisframe_y_adjust_old = 0;
int visible_left_border_old = 0;
int puae_minfirstline = VBLANK_ENDLINE_PAL;

int retro_thisframe_first_drawn_line = -1, retro_thisframe_last_drawn_line = -1;
int retro_thisframe_first_drawn_line_old = -1, retro_thisframe_last_drawn_line_old = -1;
int retro_thisframe_first_drawn_line_start = -1, retro_thisframe_last_drawn_line_start = -1;
int retro_thisframe_counter = 0;
int retro_min_diwstart = MAX_STOP, retro_max_diwstop = 0;
int retro_min_diwstart_old = -1, retro_max_diwstop_old = -1;
int retro_diwstartstop_counter = 0;
bool locked_video_horizontal = false;

bool retro_av_info_is_lace = false;
bool retro_av_info_is_ntsc = false;
bool retro_av_info_change_timing = true;
bool retro_av_info_change_geometry = true;
bool request_update_av_info = true;
int request_init_custom_timer = 0;
bool request_reset_drawing = false;
int old_frame = 0;
float aspect_ratio = 0.0f;

bool g_started = false;   // the first frame has set the canvas up
bool g_lace_seen = false; // what WinUAE said last frame (PuAE hears it from compute_framesync)
bool g_ntsc_seen = false;
int g_drawn_vlb = 218; // the left border and top line the frame being shown was drawn with
int g_drawn_ya = VBLANK_ENDLINE_PAL;

void geometry_of(int config, int& w, int& h)
{
    w = PUAE_VIDEO_WIDTH;
    if (!(config & PUAE_VIDEO_HIRES) && !(config & PUAE_VIDEO_SUPERHIRES)) {
        w = PUAE_VIDEO_WIDTH / 2;
    } else if (config & PUAE_VIDEO_SUPERHIRES) {
        w = PUAE_VIDEO_WIDTH * 2;
    }
    h = (config & PUAE_VIDEO_NTSC) ? PUAE_VIDEO_HEIGHT_NTSC : PUAE_VIDEO_HEIGHT_PAL;
    if (!(config & PUAE_VIDEO_DOUBLELINE)) {
        h /= 2;
    }
}

void retro_set_geometry(int config)
{
    geometry_of(config, retrow, retroh);
}

float retro_get_aspect_ratio(unsigned int width, unsigned int height, bool pixel_aspect)
{
    double ar = 1;
    double par = 1;
    if (video_config_geometry & PUAE_VIDEO_NTSC) {
        par = 28512.0f / 33173.0f;
    } else if (video_config_geometry & PUAE_VIDEO_PAL) {
        par = 9600000.0f / 9221927.0f;
    }
    ar = height ? ((double)width / (double)height) * par : 0;
    if (video_config_geometry & PUAE_VIDEO_DOUBLELINE) {
        if (video_config_geometry & PUAE_VIDEO_HIRES) {
            ;
        } else if (video_config_geometry & PUAE_VIDEO_SUPERHIRES) {
            ar /= 2.0f;
        }
    } else {
        if (video_config_geometry & PUAE_VIDEO_HIRES) {
            ar /= 2.0f;
        } else if (video_config_geometry & PUAE_VIDEO_SUPERHIRES) {
            ar /= 4.0f;
        }
    }
    if (pixel_aspect) {
        return (float)par;
    }
    return (float)ar;
}

// update_variables(): the resolution and line mode options. `running`: the machine has run
// (libretro_runloop_active), so a change goes to WinUAE's prefs.
void apply_options(bool running)
{
    const int video_config_old = video_config;
    // puae_video_resolution
    int res = g_opt.resolution;
    if (g_opt.resolution_auto) {
        res = (video_config_old & PUAE_VIDEO_SUPERHIRES) ? RES_SUPERHIRES : RES_HIRES;
    }
    video_config &= ~(PUAE_VIDEO_HIRES | PUAE_VIDEO_SUPERHIRES);
    if (res == RES_HIRES) {
        video_config |= PUAE_VIDEO_HIRES;
        retro_max_diwlastword = retro_max_diwlastword_hires;
        width_multiplier = 2;
    } else if (res == RES_SUPERHIRES) {
        video_config |= PUAE_VIDEO_SUPERHIRES;
        retro_max_diwlastword = retro_max_diwlastword_hires * 2;
        width_multiplier = 4;
    } else {
        retro_max_diwlastword = retro_max_diwlastword_hires / 2;
        width_multiplier = 1;
    }
    // puae_video_vresolution
    bool dbl = g_opt.vresolution_double;
    if (g_opt.vresolution_auto) {
        dbl = (video_config_old & PUAE_VIDEO_DOUBLELINE) != 0;
    }
    if (retro_max_diwlastword < retro_max_diwlastword_hires) {
        dbl = false; // lores can't be line-doubled
    }
    if (dbl) {
        video_config |= PUAE_VIDEO_DOUBLELINE;
    } else {
        video_config &= ~PUAE_VIDEO_DOUBLELINE;
    }
    if (running) {
        if (changed_prefs.gfx_resolution != res ||
            changed_prefs.gfx_vresolution != (dbl ? VRES_DOUBLE : VRES_NONDOUBLE)) {
            changed_prefs.gfx_resolution = res;
            changed_prefs.gfx_vresolution = dbl ? VRES_DOUBLE : VRES_NONDOUBLE;
            set_config_changed();
        }
        if (video_config != video_config_old) {
            request_init_custom_timer = 2;
        }
    }
    request_update_av_info = true;
}

bool update_vresolution(bool update)
{
    int tmp_interlace_seen = retro_av_info_is_lace;
    if (!(video_config & PUAE_VIDEO_HIRES) && !(video_config & PUAE_VIDEO_SUPERHIRES)) {
        tmp_interlace_seen = 0;
    }
    switch (tmp_interlace_seen) {
    case 1:
        if (!(video_config & PUAE_VIDEO_DOUBLELINE)) {
            if (!update) {
                return true;
            }
            video_config |= PUAE_VIDEO_DOUBLELINE;
            changed_prefs.gfx_vresolution = VRES_DOUBLE;
            set_config_changed();
            defaulth = retroh =
                (video_config & PUAE_VIDEO_NTSC) ? PUAE_VIDEO_HEIGHT_NTSC : PUAE_VIDEO_HEIGHT_PAL;
            return true;
        }
        break;
    case 0:
        if (video_config & PUAE_VIDEO_DOUBLELINE) {
            if (!update) {
                return true;
            }
            video_config &= ~PUAE_VIDEO_DOUBLELINE;
            changed_prefs.gfx_vresolution = VRES_NONDOUBLE;
            set_config_changed();
            defaulth = retroh =
                ((video_config & PUAE_VIDEO_NTSC) ? PUAE_VIDEO_HEIGHT_NTSC : PUAE_VIDEO_HEIGHT_PAL) /
                2;
            return true;
        }
        break;
    }
    return false;
}

void update_video_center_vertical(void)
{
    const int retroh_crop_normal =
        (video_config & PUAE_VIDEO_DOUBLELINE) ? retroh_crop / 2 : retroh_crop;
    int thisframe_y_adjust_new = thisframe_y_adjust_old;
    const int thisframe_y_adjust_cur = thisframe_y_adjust;
    const int first_drawn_limit = 150;
    const int last_drawn_limit = 150;

    thisframe_y_adjust = puae_minfirstline;

    if (!g_opt.vertical_auto) {
        thisframe_y_adjust_new = thisframe_y_adjust + g_opt.vertical;
    } else if (retro_thisframe_first_drawn_line != retro_thisframe_last_drawn_line &&
               (retro_thisframe_first_drawn_line > 0 && retro_thisframe_last_drawn_line > 0) &&
               (retro_thisframe_first_drawn_line < first_drawn_limit ||
                retro_thisframe_last_drawn_line > last_drawn_limit)) {
        thisframe_y_adjust_new =
            (retro_thisframe_last_drawn_line - retro_thisframe_first_drawn_line -
             retroh_crop_normal) / 2 + retro_thisframe_first_drawn_line;
    } else if (retro_thisframe_first_drawn_line == -1 && retro_thisframe_last_drawn_line == -1 &&
               thisframe_y_adjust_old != 0) {
        thisframe_y_adjust_new = thisframe_y_adjust_old;
    }

    thisframe_y_adjust_new = (thisframe_y_adjust_new < 0) ? 0 : thisframe_y_adjust_new;
    thisframe_y_adjust_new = (thisframe_y_adjust_new > (puae_minfirstline + 70)) ? (puae_minfirstline + 70)
                                                                            : thisframe_y_adjust_new;
    thisframe_y_adjust_old = thisframe_y_adjust_new;

    if (thisframe_y_adjust_new < thisframe_y_adjust && !g_opt.vertical_auto) {
        const int diff = thisframe_y_adjust - thisframe_y_adjust_new;
        thisframe_y_adjust -= diff;
        thisframe_y_adjust_new -= diff;
    }
    if (retroh == retroh_crop) {
        thisframe_y_adjust = thisframe_y_adjust_new = puae_minfirstline;
    }
    thisframe_y_adjust_new -= thisframe_y_adjust;
    thisframe_y_adjust_new = (thisframe_y_adjust_new < 0) ? 0 : thisframe_y_adjust_new;
    retroy_crop = thisframe_y_adjust_new * ((video_config & PUAE_VIDEO_DOUBLELINE) ? 2 : 1);

    if (thisframe_y_adjust != thisframe_y_adjust_cur) {
        request_reset_drawing = true;
    }
    retro_thisframe_counter = 0;
}

void update_video_center_horizontal(void)
{
    const int default_left_border = (retro_max_diwlastword - retrow);
    int visible_left_border_new = retro_max_diwlastword - retrow + ((retrow - retrow_crop) / 2);
    const int visible_left_border_cur = visible_left_border;
    const int min_diwstart_limit = 162 * width_multiplier;
    const int max_diwstop_limit = 300 * width_multiplier;

    visible_left_border = default_left_border;

    if (locked_video_horizontal) {
        ;
    } else if (!g_opt.horizontal_auto) {
        visible_left_border_new = visible_left_border + (g_opt.horizontal * width_multiplier);
    } else if (retro_min_diwstart != retro_max_diwstop && retro_min_diwstart > 0 &&
               retro_max_diwstop > 0 && retro_min_diwstart < min_diwstart_limit &&
               retro_max_diwstop > max_diwstop_limit &&
               (retro_max_diwstop - retro_min_diwstart) <=
                   (retrow_crop + (4 * width_multiplier))) {
        visible_left_border_new =
            (retro_max_diwstop - retro_min_diwstart - retrow_crop) / 2 + retro_min_diwstart;
    } else if (retro_min_diwstart == MAX_STOP && retro_max_diwstop == 0 &&
               visible_left_border != 0) {
        visible_left_border_new = visible_left_border;
    }

    if (g_opt.horizontal_auto && retro_max_diwstop < retro_min_diwstart) {
        visible_left_border_new = default_left_border; // CD32 boot
    }

    visible_left_border_new = (visible_left_border_new < 0) ? 0 : visible_left_border_new;
    visible_left_border_new = (visible_left_border_new / width_multiplier > 150)
                                  ? (150 * width_multiplier)
                                  : visible_left_border_new;
    visible_left_border_old = visible_left_border;

    if (visible_left_border_new < visible_left_border) {
        const int diff = visible_left_border - visible_left_border_new;
        visible_left_border -= diff;
        visible_left_border_new -= diff;
        if (visible_left_border < 93 * width_multiplier) {
            visible_left_border = visible_left_border_new = 93 * width_multiplier;
        }
    }

    visible_left_border_new -= visible_left_border;
    visible_left_border_new = (visible_left_border_new < 0) ? 0 : visible_left_border_new;
    // Peekaboo's PuAE patch 1360: the crop stays inside the row.
    if (visible_left_border_new > retrow - retrow_crop) {
        visible_left_border_new = (retrow > retrow_crop) ? (retrow - retrow_crop) : 0;
    }
    if (retrox_crop != visible_left_border_new) {
        retrox_crop = visible_left_border_new;
    }
    if (visible_left_border != visible_left_border_cur) {
        request_reset_drawing = true;
    }
    retro_diwstartstop_counter = 0;
}

void update_audiovideo(void)
{
    // Automatic video resolution ("auto": lores shown as hires).
    if (g_opt.resolution_auto && retro_min_diwstart != MAX_STOP) {
        int current_resolution = detected_screen_resolution;
        bool request_init_custom = false;
        if (current_resolution == 0) {
            current_resolution = RES_HIRES;
        }
        if (peekaboo_custom_bplcon0() & BEAMCON0_CSCBEN) {
            current_resolution = -1;
        }
        switch (current_resolution) {
        case RES_HIRES:
            if (!(video_config & PUAE_VIDEO_HIRES)) {
                changed_prefs.gfx_resolution = RES_HIRES;
                set_config_changed();
                video_config |= PUAE_VIDEO_HIRES;
                video_config &= ~PUAE_VIDEO_SUPERHIRES;
                defaultw = retrow = PUAE_VIDEO_WIDTH;
                retro_max_diwlastword = retro_max_diwlastword_hires;
                request_init_custom = true;
            }
            break;
        case RES_SUPERHIRES:
            if (!(video_config & PUAE_VIDEO_SUPERHIRES)) {
                changed_prefs.gfx_resolution = RES_SUPERHIRES;
                set_config_changed();
                video_config |= PUAE_VIDEO_SUPERHIRES;
                video_config &= ~PUAE_VIDEO_HIRES;
                defaultw = retrow = PUAE_VIDEO_WIDTH * 2;
                retro_max_diwlastword = retro_max_diwlastword_hires * 2;
                request_init_custom = true;
            }
            break;
        default:
            break;
        }
        if (request_init_custom) {
            request_init_custom_timer = 2;
            retro_min_diwstart_old = -1;
            retro_max_diwstop_old = -1;
        }
    }

    // Automatic line mode.
    if (g_opt.vresolution_auto && !request_init_custom_timer) {
        if (update_vresolution(false)) {
            request_update_av_info = true;
        }
    }
    if (request_init_custom_timer > 0) {
        request_update_av_info = true;
    }

    const int crop_id = g_opt.crop_id;
    if (g_opt.vertical_auto && crop_id != 0) {
        if (retro_thisframe_first_drawn_line == -1 && retro_thisframe_first_drawn_line_old != -1) {
            retro_thisframe_first_drawn_line = retro_thisframe_first_drawn_line_old;
        }
        if (retro_thisframe_last_drawn_line == -1 && retro_thisframe_last_drawn_line_old != -1) {
            retro_thisframe_last_drawn_line = retro_thisframe_last_drawn_line_old;
        }
        if (retro_thisframe_last_drawn_line < retro_thisframe_first_drawn_line &&
            retro_thisframe_last_drawn_line_old != -1) {
            retro_thisframe_last_drawn_line = retro_thisframe_last_drawn_line_old;
        }
    }

    // Automatic vertical offset.
    if (g_opt.vertical_auto && crop_id != 0 &&
        ((retro_thisframe_first_drawn_line != retro_thisframe_last_drawn_line) ||
         (retro_thisframe_first_drawn_line == -1 && retro_thisframe_last_drawn_line == -1))) {
        const int min_height = 4;
        int retro_thisframe_height =
            retro_thisframe_last_drawn_line - retro_thisframe_first_drawn_line + 1;
        retro_thisframe_height = retro_thisframe_height < 200 ? 200 : retro_thisframe_height;
        const int first_delta =
            abs(retro_thisframe_first_drawn_line_old - retro_thisframe_first_drawn_line);
        const int last_delta =
            abs(retro_thisframe_last_drawn_line_old - retro_thisframe_last_drawn_line);
        // PuAE's `delta > ((double && lace) ? 1 : 0)` parses as `(delta > (double && lace)) ? 1 : 0`.
        const int laced_double =
            ((video_config & PUAE_VIDEO_DOUBLELINE) && retro_av_info_is_lace) ? 1 : 0;

        if (retro_thisframe_first_drawn_line == retro_thisframe_first_drawn_line_old &&
            retro_thisframe_first_drawn_line == retro_thisframe_last_drawn_line_old &&
            retro_thisframe_first_drawn_line == -1 && retro_thisframe_last_drawn_line < 50) {
            retro_thisframe_first_drawn_line =
                changed_prefs.ntscmode ? NTSC_KS2_CROP_SAFE_FIRST_LINE : PAL_KS2_CROP_SAFE_FIRST_LINE;
            retro_thisframe_last_drawn_line =
                changed_prefs.ntscmode ? NTSC_KS2_CROP_SAFE_LAST_LINE : PAL_KS2_CROP_SAFE_LAST_LINE;
            retro_thisframe_first_drawn_line_start = retro_thisframe_first_drawn_line_old =
                retro_thisframe_first_drawn_line;
            retro_thisframe_last_drawn_line_start = retro_thisframe_last_drawn_line_old =
                retro_thisframe_last_drawn_line;
        }

        if ((retro_thisframe_first_drawn_line != retro_thisframe_first_drawn_line_old ||
             retro_thisframe_last_drawn_line != retro_thisframe_last_drawn_line_old) &&
            retro_thisframe_first_drawn_line != -1 && retro_thisframe_last_drawn_line != -1 &&
            retro_thisframe_last_drawn_line - retro_thisframe_first_drawn_line > min_height &&
            ((first_delta > laced_double) ? 1 : 0 || (last_delta > laced_double) ? 1 : 0)) {
            if (retro_thisframe_first_drawn_line_start == -1 &&
                retro_thisframe_last_drawn_line_start == -1) {
                request_update_av_info = true;
            }
            if ((retro_thisframe_first_drawn_line_start == retro_thisframe_first_drawn_line &&
                 retro_thisframe_last_drawn_line_start == retro_thisframe_last_drawn_line) ||
                (retro_thisframe_first_drawn_line_old == retro_thisframe_first_drawn_line &&
                 retro_thisframe_last_drawn_line_old == retro_thisframe_last_drawn_line)) {
                retro_thisframe_counter = 0;
            }
            if (!retro_thisframe_counter) {
                if ((first_delta > laced_double) ? 1 : 0) {
                    retro_thisframe_first_drawn_line_start =
                        (retro_thisframe_first_drawn_line_old > 0)
                            ? retro_thisframe_first_drawn_line_old
                            : retro_thisframe_first_drawn_line;
                }
                if ((last_delta > laced_double) ? 1 : 0) {
                    retro_thisframe_last_drawn_line_start =
                        (retro_thisframe_last_drawn_line_old > 0)
                            ? retro_thisframe_last_drawn_line_old
                            : retro_thisframe_last_drawn_line;
                }
            }
            if (retro_thisframe_first_drawn_line_start != retro_thisframe_first_drawn_line ||
                retro_thisframe_last_drawn_line_start != retro_thisframe_last_drawn_line) {
                retro_thisframe_counter = 1;
            }
            if (!g_opt.crop_delay && !retro_av_info_is_lace) {
                request_update_av_info = true;
            }
            if ((first_delta > 15) || (last_delta > 15 && last_delta < 115)) {
                request_update_av_info = true;
            }
            if (retro_thisframe_height == retroh_crop ||
                (!retro_thisframe_counter && retro_thisframe_height - retroh_crop > 15)) {
                request_update_av_info = true;
            }
            if (last_delta > 47 && last_delta < 189) {
                retro_thisframe_counter++;
            }
            if (first_delta > 165 && last_delta < 2 &&
                retro_thisframe_first_drawn_line > retro_thisframe_first_drawn_line_old) {
                retro_thisframe_counter = 0;
                request_update_av_info = false;
            }
            if (request_update_av_info) {
                retro_thisframe_counter = 0;
            }
            retro_thisframe_first_drawn_line_old = retro_thisframe_first_drawn_line;
            retro_thisframe_last_drawn_line_old = retro_thisframe_last_drawn_line;
        } else if (retro_thisframe_counter > 0 && retro_thisframe_first_drawn_line != -1 &&
                   retro_thisframe_last_drawn_line != -1 &&
                   retro_thisframe_first_drawn_line == retro_thisframe_first_drawn_line_old &&
                   retro_thisframe_last_drawn_line == retro_thisframe_last_drawn_line_old) {
            int counter_max = 4;
            if (abs(retro_thisframe_first_drawn_line_start - retro_thisframe_first_drawn_line) < 2 ||
                abs(retro_thisframe_last_drawn_line_start - retro_thisframe_last_drawn_line) < 2) {
                counter_max *= 2;
            }
            if (retro_thisframe_counter > 0) {
                retro_thisframe_counter++;
            }
            if (retro_thisframe_first_drawn_line == retro_thisframe_first_drawn_line_start &&
                retro_thisframe_last_drawn_line == retro_thisframe_last_drawn_line_start) {
                retro_av_info_change_geometry = false;
            }
            if (retro_thisframe_first_drawn_line != retro_thisframe_first_drawn_line_start &&
                abs(retro_thisframe_first_drawn_line_start - retro_thisframe_first_drawn_line) > 1 &&
                abs(retro_thisframe_first_drawn_line_start - retro_thisframe_first_drawn_line) < 5 &&
                abs(retro_thisframe_last_drawn_line_start - retro_thisframe_last_drawn_line) < 2) {
                retro_thisframe_counter = 1;
            }
            if (retro_thisframe_last_drawn_line > 280 &&
                retro_thisframe_last_drawn_line - retro_thisframe_first_drawn_line <
                    (min_height * 2)) {
                retro_thisframe_counter = 1;
            }
            if (retro_thisframe_counter > counter_max) {
                request_update_av_info = true;
            }
        }
        if (request_update_av_info) {
            retro_thisframe_first_drawn_line_start = retro_thisframe_first_drawn_line;
            retro_thisframe_last_drawn_line_start = retro_thisframe_last_drawn_line;
        }
    } else if (g_opt.vertical_auto && crop_id != 0 &&
               retro_thisframe_first_drawn_line == retro_thisframe_last_drawn_line &&
               retro_thisframe_first_drawn_line != -1) {
        retro_thisframe_first_drawn_line =
            changed_prefs.ntscmode ? NTSC_KS2_CROP_SAFE_FIRST_LINE : PAL_KS2_CROP_SAFE_FIRST_LINE;
        retro_thisframe_last_drawn_line =
            changed_prefs.ntscmode ? NTSC_KS2_CROP_SAFE_LAST_LINE : PAL_KS2_CROP_SAFE_LAST_LINE;
    }

    // Automatic horizontal offset.
    if (g_opt.horizontal_auto) {
        if (retro_min_diwstart == MAX_STOP && retro_max_diwstop == 0 &&
            retro_min_diwstart_old != -1 && retro_max_diwstop_old != -1) {
            retro_min_diwstart = retro_min_diwstart_old;
            retro_max_diwstop = retro_max_diwstop_old;
        }
        if ((retro_min_diwstart != retro_min_diwstart_old ||
             retro_max_diwstop != retro_max_diwstop_old) &&
            retro_min_diwstart != MAX_STOP && retro_max_diwstop != 0 &&
            !locked_video_horizontal) {
            retro_diwstartstop_counter = 0;
            if (!g_opt.crop_delay) {
                request_update_av_info = true;
            } else {
                retro_diwstartstop_counter = 1;
            }
            retro_min_diwstart_old = retro_min_diwstart;
            retro_max_diwstop_old = retro_max_diwstop;
        } else if (retro_diwstartstop_counter > 0 &&
                   retro_min_diwstart == retro_min_diwstart_old &&
                   retro_max_diwstop == retro_max_diwstop_old && retro_min_diwstart_old > 0 &&
                   retro_max_diwstop_old > 0) {
            retro_diwstartstop_counter++;
            if (retro_diwstartstop_counter > 3) {
                request_update_av_info = true;
            }
        }
    }
}

void retro_update_av_info(void)
{
    const bool isntsc = retro_av_info_is_ntsc;
    const bool islace = retro_av_info_is_lace;
    bool change_timing = retro_av_info_change_timing;
    bool change_geometry = retro_av_info_change_geometry;
    const int base_width_old = retrow_crop;
    const int base_height_old = retroh_crop;
    const float aspect_ratio_old = aspect_ratio;
    (void)islace;

    request_update_av_info = false;
    retro_av_info_change_timing = false;
    retro_av_info_change_geometry = true;

    const int video_config_old = video_config;
    video_config_geometry = video_config;
    if (change_timing) {
        if (isntsc && (video_config & PUAE_VIDEO_PAL)) {
            video_config |= PUAE_VIDEO_NTSC;
            video_config &= ~PUAE_VIDEO_PAL;
        } else if (!isntsc && (video_config & PUAE_VIDEO_NTSC)) {
            video_config |= PUAE_VIDEO_PAL;
            video_config &= ~PUAE_VIDEO_NTSC;
        }
        if (video_config_geometry != video_config) {
            request_init_custom_timer = 2;
        }
        video_config_geometry = video_config;
        if (video_config_old == video_config) {
            change_timing = false;
            change_geometry = true;
        }
    }
    puae_minfirstline = (video_config & PUAE_VIDEO_NTSC) ? VBLANK_ENDLINE_NTSC : VBLANK_ENDLINE_PAL;

    retro_set_geometry(video_config_geometry);

    if (g_opt.vresolution_auto) {
        if (update_vresolution(true)) {
            request_init_custom_timer = 2;
            return;
        }
    }

    if (video_config & PUAE_VIDEO_SUPERHIRES) {
        width_multiplier = 4;
    } else if (video_config & PUAE_VIDEO_HIRES) {
        width_multiplier = 2;
    } else {
        width_multiplier = 1;
    }
    if (change_timing) {
        defaultw = retrow;
        defaulth = retroh;
    }

    const int crop_id = g_opt.crop_id;
    switch (crop_id) {
    case CROP_MINIMUM:
        retrow_crop = 360;
        retroh_crop = (video_config_geometry & PUAE_VIDEO_NTSC) ? 240 : 270;
        break;
    case CROP_SMALLER:
        retrow_crop = 348;
        retroh_crop = (video_config_geometry & PUAE_VIDEO_NTSC) ? 240 : 264;
        break;
    case CROP_SMALL:
        retrow_crop = 336;
        retroh_crop = (video_config_geometry & PUAE_VIDEO_NTSC) ? 240 : 256;
        break;
    case CROP_MEDIUM:
        retrow_crop = 320;
        retroh_crop = 240;
        break;
    case CROP_LARGE:
        retrow_crop = 320;
        retroh_crop = 224;
        break;
    case CROP_LARGER:
        retrow_crop = 320;
        retroh_crop = 216;
        break;
    case CROP_MAXIMUM:
        retrow_crop = 320;
        retroh_crop = 200;
        break;
    case CROP_AUTO:
        retrow_crop /= width_multiplier;
        if (retro_min_diwstart != retro_max_diwstop && retro_min_diwstart > 0 &&
            retro_max_diwstop > 0) {
            retrow_crop =
                (retro_max_diwstop / width_multiplier) - (retro_min_diwstart / width_multiplier);
        }
        retrow_crop = (retrow_crop < 320) ? 320 : retrow_crop;
        if (retro_thisframe_first_drawn_line != retro_thisframe_last_drawn_line &&
            retro_thisframe_first_drawn_line > 0 && retro_thisframe_last_drawn_line > 0) {
            retroh_crop = retro_thisframe_last_drawn_line - retro_thisframe_first_drawn_line + 1;
        }
        retroh_crop = (retroh_crop < 200) ? 200 : retroh_crop;
        // PuAE's precedence: the whole comparison picks 2 or 1, so this always holds.
        if (defaulth > retroh &&
            (retroh_crop > retroh * (video_config & PUAE_VIDEO_DOUBLELINE) ? 2 : 1)) {
            retroh = defaulth;
        }
        break;
    default:
        retrow_crop = retrow;
        retroh_crop = retroh;
        break;
    }

    if (crop_id > 0) {
        float crop_dar = 0;
        const float crop_par = retro_get_aspect_ratio(0, 0, true);
        const int retroh_crop_o = retroh_crop;
        switch (g_opt.crop_mode_id) {
        case CROP_MODE_BOTH:
            break;
        case CROP_MODE_VERTICAL:
            retrow_crop = retrow;
            break;
        case CROP_MODE_HORIZONTAL:
            retroh_crop = retroh;
            break;
        case CROP_MODE_16_9:
        case CROP_MODE_16_10:
            crop_dar = g_opt.crop_mode_id == CROP_MODE_16_9 ? (float)16 / 9 : (float)16 / 10;
            retrow_crop = retrow;
            if (retroh_crop < (int)(retrow_crop * width_multiplier / crop_dar * crop_par)) {
                retrow_crop = (int)(retroh_crop * crop_dar / crop_par);
            }
            break;
        case CROP_MODE_4_3:
        case CROP_MODE_5_4:
            crop_dar = g_opt.crop_mode_id == CROP_MODE_4_3 ? (float)4 / 3 : (float)5 / 4;
            if (retroh_crop < (int)(retrow_crop * width_multiplier / crop_dar * crop_par)) {
                retroh_crop = (int)(retrow_crop / crop_dar * crop_par);
                if (retroh_crop < retroh_crop_o) {
                    retroh_crop = retroh_crop_o;
                }
                retrow_crop = (int)(retroh_crop * crop_dar / crop_par);
            }
            break;
        }
        if (retroh_crop > retroh) {
            retroh_crop /= 2;
        }
        retroh_crop = (retroh_crop < 200) ? 200 : retroh_crop;
        retroh_crop *= (video_config & PUAE_VIDEO_DOUBLELINE) ? 2 : 1;
        if (retroh_crop > retroh) {
            retroh_crop = retroh;
        }
        retrow_crop = (retrow_crop < 320) ? 320 : retrow_crop;
        retrow_crop = (int)(retrow_crop / 2) * 2;
        retrow_crop *= width_multiplier;
        if (retrow_crop > retrow) {
            retrow_crop = retrow;
        }
    }

    if (retrow > retrow_max) {
        retrow_max = retrow;
        change_timing = true;
    }
    if (retroh > retroh_max) {
        retroh_max = retroh;
        change_timing = true;
    }

    update_video_center_vertical();
    update_video_center_horizontal();

    const float aspect = retro_get_aspect_ratio(retrow_crop, retroh_crop, false);
    if (base_width_old == retrow_crop && base_height_old == retroh_crop &&
        aspect_ratio_old == aspect) {
        change_geometry = false;
    }
    if (change_timing || change_geometry) {
        PkcEvent ev{};
        ev.size = sizeof(ev);
        ev.kind = PKC_EVENT_GEOMETRY;
        ev.x = retrow_crop;
        ev.y = retroh_crop;
        pkl_push_event(ev);
        aspect_ratio = aspect;
    }
}

// unlockscr()'s numbers, from WinUAE's per-frame totals: the first and last lines bitplanes were
// fetched on (PuAE's thisframe_first/last_drawn_line, -1 for none) and the display window's left
// and right edges (min_diwstart, max_diwstop: MAX_STOP and 0 for none) in pixels of
// width_multiplier to a lores pixel.
//
// Calibrated against PuAE with tests/native/picture_probe.s: WinUAE counts lines from the
// vertical sync (PAL vpos 3), where PuAE's line number is vpos + 1, so 4 apart; its DIW words
// are super-hires pixels from 36 lores pixels later than PuAE's window coordinates.
constexpr int kLineOffset = 4;
constexpr int kDiwOffset = 36 << RES_MAX;

void measure(int& first, int& last, int& diwstart, int& diwstop)
{
    if (plffirstline_total >= 30000 || plflastline_total < plffirstline_total) {
        first = last = -1;
    } else {
        // PuAE takes no first line above the vertical blank's end (custom.c, finish_decisions).
        first = std::max(plffirstline_total + kLineOffset, puae_minfirstline);
        last = plflastline_total + kLineOffset;
        if (last < first) {
            first = last = -1;
        }
    }
    if (diwfirstword_total >= 30000 || diwlastword_total <= diwfirstword_total) {
        diwstart = MAX_STOP;
        diwstop = 0;
    } else {
        diwstart = ((diwfirstword_total + kDiwOffset) * width_multiplier) >> RES_MAX;
        diwstop = ((diwlastword_total + kDiwOffset) * width_multiplier) >> RES_MAX;
    }
}

// "auto", or a whole number: one outside lo..hi is 0, as PuAE has it. False when it is neither.
bool parse_position(const std::string& value, int lo, int hi, bool& is_auto, int& out)
{
    if (value == "auto") {
        is_auto = true;
        out = 0;
        return true;
    }
    char* end = nullptr;
    const long v = strtol(value.c_str(), &end, 10);
    if (value.empty() || !end || *end != 0) {
        return false;
    }
    is_auto = false;
    out = (v < lo || v > hi) ? 0 : int(v);
    return true;
}

} // namespace

bool pkl_picture_option(const std::string& key, const std::string& value, std::string& error,
                        bool apply)
{
    static const char* const crops[] = {"disabled", "minimum", "smaller", "small", "medium",
                                        "large",    "larger",  "maximum", "auto"};
    static const char* const modes[] = {"both", "vertical", "horizontal", "16:9",
                                        "16:10", "4:3", "5:4"};
    Options o = g_opt;
    bool ok = false;
    if (key == "peekaboo.picture.crop") {
        for (int i = 0; i < 9; i++) {
            if (value == crops[i]) {
                o.crop_id = i;
                ok = true;
            }
        }
    } else if (key == "peekaboo.picture.crop_mode") {
        for (int i = 0; i < 7; i++) {
            if (value == modes[i]) {
                o.crop_mode_id = i;
                ok = true;
            }
        }
    } else if (key == "peekaboo.picture.crop_delay") {
        ok = value == "enabled" || value == "disabled";
        o.crop_delay = value != "disabled";
    } else if (key == "peekaboo.picture.vertical_pos") {
        ok = parse_position(value, -VBLANK_ENDLINE_PAL, 70, o.vertical_auto, o.vertical);
    } else if (key == "peekaboo.picture.horizontal_pos") {
        int h = 0;
        ok = parse_position(value, -40, 40, o.horizontal_auto, h);
        o.horizontal = -h;
    } else if (key == "peekaboo.picture.resolution") {
        ok = true;
        o.resolution_auto = value == "auto";
        if (value == "lores") {
            o.resolution = RES_LORES;
        } else if (value == "hires") {
            o.resolution = RES_HIRES;
        } else if (value == "superhires") {
            o.resolution = RES_SUPERHIRES;
        } else if (value != "auto") {
            ok = false;
        }
    } else if (key == "peekaboo.picture.vresolution") {
        ok = value == "auto" || value == "single" || value == "double";
        o.vresolution_auto = value == "auto";
        o.vresolution_double = value == "double";
    } else {
        error = "not a picture key";
        return false;
    }
    if (!ok) {
        error = "'" + value + "' isn't a value " + key + " takes";
        return false;
    }
    if (apply && memcmp(&o, &g_opt, sizeof(o)) != 0) {
        g_opt = o;
        g_opt_changed = true;
    }
    return true;
}

void pkl_picture_reset(void)
{
    g_opt = Options{};
    g_started = false;
    g_opt_changed = true;
}

void pkl_picture_canvas(bool ntsc, int& width, int& height, int& max_width, int& max_height,
                        float& aspect)
{
    int config = ntsc ? PUAE_VIDEO_NTSC : PUAE_VIDEO_PAL;
    const int res = g_opt.resolution_auto ? RES_HIRES : g_opt.resolution;
    if (res == RES_HIRES) {
        config |= PUAE_VIDEO_HIRES;
    } else if (res == RES_SUPERHIRES) {
        config |= PUAE_VIDEO_SUPERHIRES;
    }
    if (!g_opt.vresolution_auto && g_opt.vresolution_double && res != RES_LORES) {
        config |= PUAE_VIDEO_DOUBLELINE;
    }
    geometry_of(config, width, height);
    max_width = width > PUAE_VIDEO_WIDTH ? width : PUAE_VIDEO_WIDTH;
    max_height = ntsc ? PUAE_VIDEO_HEIGHT_NTSC : PUAE_VIDEO_HEIGHT_PAL;
    aspect = float(PUAE_VIDEO_WIDTH) / float(max_height);
}

// The window of the frame PuAE would hand over, in WinUAE's terms, worked out once a frame as the
// frame is shown (pkl_frame_present). The first frame sets the canvas up as PuAE's load does.
void pkl_picture_frame(PklPicture& out)
{
    const bool lace = interlace_seen > 0;
    const bool ntsc = currprefs.ntscmode != 0;
    if (!g_started) {
        g_started = true;
        video_config = (ntsc ? PUAE_VIDEO_NTSC : PUAE_VIDEO_PAL) | PUAE_VIDEO_HIRES;
        apply_options(false);
        // The line mode WinUAE was configured with.
        if (currprefs.gfx_vresolution && (video_config & (PUAE_VIDEO_HIRES | PUAE_VIDEO_SUPERHIRES))) {
            video_config |= PUAE_VIDEO_DOUBLELINE;
        }
        video_config_geometry = video_config;
        retro_set_geometry(video_config);
        defaultw = retrow_crop = retrow;
        defaulth = retroh_crop = retroh;
        retrox_crop = retroy_crop = 0;
        puae_minfirstline = ntsc ? VBLANK_ENDLINE_NTSC : VBLANK_ENDLINE_PAL;
        visible_left_border = retro_max_diwlastword - retrow;
        thisframe_y_adjust = puae_minfirstline;
        thisframe_y_adjust_old = 0;
        retro_thisframe_first_drawn_line_old = retro_thisframe_last_drawn_line_old = -1;
        retro_thisframe_first_drawn_line_start = retro_thisframe_last_drawn_line_start = -1;
        retro_thisframe_counter = 0;
        retro_min_diwstart_old = retro_max_diwstop_old = -1;
        retro_diwstartstop_counter = 0;
        locked_video_horizontal = false;
        retrow_max = retrow > 720 ? retrow : 720;
        retroh_max = 574;
        request_init_custom_timer = 0;
        request_reset_drawing = false;
        old_frame = 0;
        aspect_ratio = retro_get_aspect_ratio(retrow, retroh, false);
        g_lace_seen = lace;
        g_ntsc_seen = ntsc;
        retro_av_info_is_lace = lace;
        retro_av_info_is_ntsc = ntsc;
        retro_av_info_change_timing = true;
        request_update_av_info = true;
        g_drawn_vlb = visible_left_border;
        g_drawn_ya = thisframe_y_adjust;
        g_opt_changed = false;
    } else if (g_opt_changed) {
        g_opt_changed = false;
        apply_options(true);
    }
    // compute_framesync() tells PuAE when the field rate or the interlace changes.
    if (lace != g_lace_seen || ntsc != g_ntsc_seen) {
        g_lace_seen = lace;
        g_ntsc_seen = ntsc;
        retro_av_info_is_lace = lace;
        retro_av_info_is_ntsc = ntsc;
        retro_av_info_change_timing = true;
        request_update_av_info = true;
    }

    // unlockscr(): this frame's drawn lines and display window, in PuAE's terms.
    measure(retro_thisframe_first_drawn_line, retro_thisframe_last_drawn_line, retro_min_diwstart,
            retro_max_diwstop);
    if (!retro_av_info_is_lace &&
        (retro_thisframe_last_drawn_line - retro_thisframe_first_drawn_line + 1) % 2) {
        retro_thisframe_last_drawn_line++;
    }
    if (retro_thisframe_first_drawn_line > 0) {
        retro_thisframe_first_drawn_line--;
    }
    if (retro_thisframe_last_drawn_line > 0) {
        retro_thisframe_last_drawn_line--;
    }
    if (!retro_thisframe_last_drawn_line) {
        retro_thisframe_last_drawn_line = -1;
    }

    update_audiovideo();
    if (request_update_av_info) {
        retro_update_av_info();
    }
    if (request_reset_drawing) {
        request_reset_drawing = false;
        if (request_init_custom_timer > 1) {
            old_frame++;
        }
    }
    if (request_init_custom_timer > 0) {
        old_frame++;
        request_init_custom_timer--;
    }

    out.repeat = old_frame > 0;
    if (old_frame) {
        old_frame--;
    }
    out.left = g_drawn_vlb + retrox_crop;
    out.width_multiplier = width_multiplier;
    out.top_line = g_drawn_ya;
    out.top_row = retroy_crop;
    out.rows_per_line = (video_config & PUAE_VIDEO_DOUBLELINE) ? 2 : 1;
    out.width = retrow_crop;
    out.height = retroh_crop;
    out.full_w = retrow;
    out.full_h = retroh;
    out.crop_x = retrox_crop;
    out.crop_y = retroy_crop;
    out.vlb = g_drawn_vlb;
    out.ya = g_drawn_ya;
    // reset_drawing(): the next frame is drawn with these (center_image keeps the border whole
    // lores pixels).
    g_drawn_vlb = visible_left_border & ~(width_multiplier - 1);
    g_drawn_ya = thisframe_y_adjust;
}
