/*
 * chipset.cpp - the chipset revisions a configuration names (PuAE's 1190), the finishing run's
 * part D1: agnusmodel=, agnussize= and denisemodel=.
 *
 * WinUAE's built_in_chipset_prefs() resets the three for the chipset_compatible= bundle, and
 * fixup_prefs() calls it each time the configuration is checked, so the rows never survive a
 * named bundle (PuAE's don't either). The values are remembered as the host's text is read
 * (configure and apply_config), and PEEKABOO_HOOK(chipset_prefs) puts them back after each
 * bundle, as PuAE's adm_chipset_prefs_hook does. "default", or no row, keeps the bundle's.
 */
// clang-format off: WinUAE's headers need this order.
#include "sysconfig.h"
#include "sysdeps.h"

#include "options.h"
// clang-format on

#include "layer.h"
#include "peekaboo_hooks.h"

#include <cctype>
#include <cstddef>
#include <string>

namespace {

// cfgfile.cpp's tables, in its order: index 0 ("default") is the bundle's.
const char* const kAgnus[] = {"default", "velvet", "a1000", "ocs", "ecs", "aga"};
const char* const kAgnusSize[] = {"default", "512k", "1m", "2m"};
const char* const kDenise[] = {"default", "velvet", "a1000_noehb", "a1000", "ocs", "ecs", "aga"};

int g_agnus = 0;
int g_agnus_size = 0;
int g_denise = 0;

std::string trimmed(const std::string& s)
{
    size_t a = 0;
    size_t b = s.size();
    while (a < b && isspace((unsigned char)s[a])) {
        a++;
    }
    while (b > a && isspace((unsigned char)s[b - 1])) {
        b--;
    }
    return s.substr(a, b - a);
}

bool same(const std::string& a, const char* b)
{
    size_t i = 0;
    for (; i < a.size() && b[i]; i++) {
        if (tolower((unsigned char)a[i]) != tolower((unsigned char)b[i])) {
            return false;
        }
    }
    return i == a.size() && !b[i];
}

template <size_t N> void note(int& slot, const char* const (&table)[N], const std::string& value)
{
    for (size_t i = 0; i < N; i++) {
        if (same(value, table[i])) {
            slot = int(i);
            return;
        }
    }
}

} // namespace

void pkl_chipset_reset(void)
{
    g_agnus = 0;
    g_agnus_size = 0;
    g_denise = 0;
}

void pkl_chipset_note(const std::string& key, const std::string& value)
{
    const std::string k = trimmed(key);
    const std::string v = trimmed(value);
    if (k == "agnusmodel") {
        note(g_agnus, kAgnus, v);
    } else if (k == "agnussize") {
        note(g_agnus_size, kAgnusSize, v);
    } else if (k == "denisemodel") {
        note(g_denise, kDenise, v);
    }
}

void pkl_chipset_note_line(const std::string& line)
{
    const size_t eq = line.find('=');
    if (eq != std::string::npos) {
        pkl_chipset_note(line.substr(0, eq), line.substr(eq + 1));
    }
}

void peekaboo_hook_chipset_prefs(struct uae_prefs* p)
{
    if (g_agnus > 0) {
        p->cs_agnusmodel = g_agnus;
    }
    if (g_agnus_size > 0) {
        p->cs_agnussize = g_agnus_size;
    }
    if (g_denise > 0) {
        p->cs_denisemodel = g_denise;
    }
}
