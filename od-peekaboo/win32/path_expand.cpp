/*
 * path_expand.cpp - od-unix's path expansion (od-unix/path_expand.h) for Windows.
 *
 * Replaces od-unix/path_expand.cpp on Windows, where an absolute path starts with a drive
 * ("C:/") or a UNC prefix ("//server/share"), not "/". Paths come back with '/' separators:
 * the rest of od-unix splits paths on '/' (getpathpart, getfilepart, fixtrailing), and Windows
 * accepts '/' everywhere a path goes. The host passes paths with '/' too.
 */
#include <direct.h> /* before sysdeps.h, whose MinGW block makes mkdir a two-argument macro */

#include "sysconfig.h"
#include "sysdeps.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include <string>

#include "path_expand.h"

static void to_forward_slashes(std::string& path)
{
    for (char& c : path) {
        if (c == '\\') {
            c = '/';
        }
    }
}

static const char* home_directory(void)
{
    const char* home = getenv("HOME");
    if (home && home[0]) {
        return home;
    }
    return getenv("USERPROFILE");
}

std::string unix_expand_path(const std::string& path)
{
    std::string out;
    const char* home = home_directory();
    if (!path.empty() && path[0] == '~' && (path.size() == 1 || path[1] == '/' || path[1] == '\\')) {
        out = home ? home : "";
        out += path.substr(1);
    } else {
        out = path;
    }

    /* $NAME and ${NAME}, as on Unix. */
    for (size_t i = 0; i < out.size(); i++) {
        if (out[i] != '$') {
            continue;
        }
        size_t start = i + 1;
        size_t end = start;
        std::string name;
        if (start < out.size() && out[start] == '{') {
            start++;
            end = out.find('}', start);
            if (end == std::string::npos) {
                continue;
            }
            name = out.substr(start, end - start);
            end++;
        } else {
            while (end < out.size() && (isalnum((unsigned char)out[end]) || out[end] == '_')) {
                end++;
            }
            name = out.substr(start, end - start);
        }
        if (name.empty()) {
            continue;
        }
        const char* value = getenv(name.c_str());
        if (!value) {
            continue;
        }
        const size_t value_len = strlen(value);
        out.replace(i, end - i, value);
        if (value_len > 0) {
            i += value_len - 1;
        }
    }
    to_forward_slashes(out);
    return out;
}

static bool has_drive(const std::string& path)
{
    return path.size() >= 2 && isalpha((unsigned char)path[0]) && path[1] == ':';
}

static bool is_absolute(const std::string& path)
{
    return (has_drive(path) && path.size() >= 3 && path[2] == '/') ||
           (path.size() >= 2 && path[0] == '/' && path[1] == '/');
}

static std::string current_directory(void)
{
    char cwd[MAX_DPATH];
    if (_getcwd(cwd, sizeof cwd)) {
        std::string out = cwd;
        to_forward_slashes(out);
        return out;
    }
    return ".";
}

std::string unix_absolute_path(const std::string& path_in, const std::string& base_in)
{
    if (path_in.empty() || path_in.find('$') != std::string::npos || path_in[0] == '~') {
        return path_in;
    }
    std::string path = path_in;
    to_forward_slashes(path);

    std::string combined;
    if (is_absolute(path) || has_drive(path) || path[0] == '/') {
        /* Absolute, drive-relative ("C:foo") or root-relative ("/foo"): _fullpath resolves the
         * last two against the current drive and directory, as Windows does. */
        combined = path;
    } else {
        std::string base = base_in.empty() ? current_directory() : base_in;
        to_forward_slashes(base);
        if (!is_absolute(base)) {
            base = current_directory() + "/" + base;
        }
        combined = base.back() == '/' ? base + path : base + "/" + path;
    }

    char full[MAX_DPATH];
    if (!_fullpath(full, combined.c_str(), sizeof full)) {
        return combined;
    }
    std::string out = full;
    to_forward_slashes(out);
    /* Like realpath: no trailing separator, except on a root ("C:/"). */
    while (out.size() > 3 && out.back() == '/') {
        out.pop_back();
    }
    return out;
}
