#ifndef VHD_PARENT_PATH_H
#define VHD_PARENT_PATH_H
#include <stddef.h>
#include <stdint.h>

/* Counted UTF-16 path syntax shared by the Win32 and kernel hosts. The caller
 * supplies the root and checks directory handles; these helpers open nothing. */
static inline int vhd_path_separator(uint16_t c)
{
    return c == '\\' || c == '/';
}

static inline int vhd_path_unc_prefix(const uint16_t *path, size_t chars)
{
    return path != NULL && chars >= 2 && path[0] == '\\' && path[1] == '\\';
}

static inline int vhd_path_drive_absolute(const uint16_t *path, size_t chars)
{
    return path != NULL && chars >= 3 && ((path[0] >= 'A' && path[0] <= 'Z') ||
        (path[0] >= 'a' && path[0] <= 'z')) &&
        path[1] == ':' && vhd_path_separator(path[2]);
}

static inline size_t vhd_path_dot_component(const uint16_t *path, size_t chars)
{
    if (chars == 1 && path[0] == '.') return 1;
    if (chars == 2 && path[0] == '.' && path[1] == '.') return 2;
    return 0;
}

static inline int vhd_path_next_component(const uint16_t *path, size_t chars, size_t *position,
    size_t *start, size_t *length)
{
    size_t pos = *position;
    while (pos < chars && vhd_path_separator(path[pos])) ++pos;
    if (pos == chars) { *position = pos; return 0; }
    *start = pos;
    while (pos < chars && !vhd_path_separator(path[pos])) ++pos;
    *length = pos - *start;
    *position = pos;
    return 1;
}

static inline int vhd_path_valid_utf16(const uint16_t *path, size_t chars)
{
    for (size_t i = 0; i < chars; ++i) {
        uint16_t ch = path[i];
        if (ch == 0) return 0;
        if (ch >= 0xd800u && ch <= 0xdbffu) {
            if (++i == chars || path[i] < 0xdc00u || path[i] > 0xdfffu) return 0;
        } else if (ch >= 0xdc00u && ch <= 0xdfffu) return 0;
    }
    return 1;
}

/* The locator reader can decode in place using an unsigned-char view. */
static inline void vhd_path_decode_utf16le(uint16_t *path, const unsigned char *raw, size_t chars)
{
    for (size_t i = 0; i < chars; ++i)
        path[i] = (uint16_t)((uint16_t)raw[i * 2] | (uint16_t)raw[i * 2 + 1] << 8);
}
#endif
