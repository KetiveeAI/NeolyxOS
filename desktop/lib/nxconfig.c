/*
 * NeolyxOS Configuration System Implementation
 * 
 * Parses .nlc (INI-style) config files for desktop shell.
 * 
 * Copyright (c) 2025 KetiveeAI
 */

#include "../include/nxconfig.h"
#include "../include/nxsec_platform.h"
#include <stddef.h>

/* ============ String Helpers ============ */

static int nxc_strlen(const char *s) {
    int len = 0;
    while (s[len]) len++;
    return len;
}

static void nxc_strcpy(char *dst, const char *src, int max) {
    int i = 0;
    while (src[i] && i < max - 1) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

static int nxc_strcmp(const char *a, const char *b) {
    while (*a && *b && *a == *b) { a++; b++; }
    return *a - *b;
}

static int nxc_atoi(const char *s) {
    int result = 0;
    int sign = 1;
    if (*s == '-') { sign = -1; s++; }
    while (*s >= '0' && *s <= '9') {
        result = result * 10 + (*s - '0');
        s++;
    }
    return result * sign;
}

static uint32_t nxc_parse_hex(const char *s) {
    uint32_t result = 0;
    /* Skip "0x" or "0X" prefix */
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        s += 2;
    }
    while (*s) {
        char c = *s++;
        int digit;
        if (c >= '0' && c <= '9') digit = c - '0';
        else if (c >= 'a' && c <= 'f') digit = 10 + c - 'a';
        else if (c >= 'A' && c <= 'F') digit = 10 + c - 'A';
        else break;
        result = (result << 4) | digit;
    }
    return result;
}

/* ============ Config Loading ============ */

/*
 * Handles are shared: every caller that loads the same path gets the same
 * handle, so the Dock, Settings and Search see one copy of user_defaults
 * and a save by one never drops a change made by another. The pool holds
 * NXC_MAX_FILES different files.
 *
 * File format (.nlc, 7-bit text):
 *   # comment            (also "; comment")
 *   [section]
 *   key = value
 * Sections and keys: 1..NXC_MAX_KEY_LEN-1 bytes of [A-Za-z0-9_.-]. Values:
 * no control bytes (UTF-8 is kept as bytes), surrounding spaces trimmed,
 * at most NXC_MAX_VALUE_LEN-1 bytes. A malformed line is skipped and counted (logged once per load);
 * it never stops the rest of the file from loading. A file larger than
 * NXC_MAX_FILE_BYTES is not read at all (defaults are used).
 *
 * The file is read and written through nxsec_platform.h (new copy, read
 * back, then rename; see there for what a power loss can leave). When the
 * file exists but cannot be read, or is over the size limit, the defaults
 * are used for this session and saving is refused, so the user's file is
 * never replaced by defaults because of a read error.
 */

#define NXC_MAX_FILES 4

static nxc_config_t g_configs[NXC_MAX_FILES];
static int g_config_count = 0;
static char g_cfg_io[NXC_MAX_FILE_BYTES + 1];

static void nxc_log(const char *a, const char *b) {
    char line[384];
    int n = 0;
    const char *parts[3] = { "[CONFIG] ", a, b };
    for (int p = 0; p < 3; p++) {
        const char *s = parts[p];
        if (!s) continue;
        while (*s && n < (int)sizeof(line) - 1) line[n++] = *s++;
    }
    line[n] = '\0';
    nxsec_log(line);
}

static int ident_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
           c == '_' || c == '.' || c == '-';
}

/* 1 when s[0..n) is a valid section or key name. */
static int ident_ok(const char *s, int n) {
    if (!s || n <= 0 || n >= NXC_MAX_KEY_LEN) return 0;
    for (int i = 0; i < n; i++) if (!ident_char(s[i])) return 0;
    return 1;
}

/* 1 when value has no control bytes and fits (bytes >= 0x80 are UTF-8). */
static int value_ok(const char *v) {
    if (!v) return 0;
    int n = 0;
    for (; v[n]; n++) {
        unsigned char c = (unsigned char)v[n];
        if (c < 0x20 || c == 0x7F) return 0;
        if (n >= NXC_MAX_VALUE_LEN - 1) return 0;
    }
    return 1;
}

static void put_default(nxc_config_t *config, const char *sec, const char *key, const char *val) {
    (void)nxc_set_string(config, sec, key, val);
}

static void load_defaults(nxc_config_t *config) {
    config->section_count = 0;
    put_default(config, "desktop", "theme", "dark");
    put_default(config, "desktop", "accent_color", "0x0000B4D8");
    put_default(config, "desktop", "dock_position", "bottom");
    put_default(config, "desktop", "menubar_transparency", "true");
    put_default(config, "dock", "icon_size", "48");
    put_default(config, "dock", "autohide", "false");
    put_default(config, "dock", "minimize_effect", "scale");
    put_default(config, "dock", "bounce_on_launch", "true");
    put_default(config, "window", "animations_enabled", "true");
    put_default(config, "window", "animation_speed", "normal");
    put_default(config, "window", "snap_enabled", "true");
    config->modified = 0;
}

int nxc_config_parse(nxc_config_t *config, const char *text, size_t len) {
    if (!config || (!text && len != 0)) return -1;
    char section[NXC_MAX_KEY_LEN];
    section[0] = '\0';
    int bad = 0;
    size_t pos = 0;
    while (pos < len) {
        size_t ls = pos;
        while (pos < len && text[pos] != '\n') pos++;
        size_t le = pos;
        pos++;                                            /* past "\n" */
        if (le > ls && text[le - 1] == '\r') le--;
        /* trim */
        while (ls < le && (text[ls] == ' ' || text[ls] == '\t')) ls++;
        while (le > ls && (text[le - 1] == ' ' || text[le - 1] == '\t')) le--;
        if (ls == le || text[ls] == '#' || text[ls] == ';') continue;
        if (le - ls > NXC_MAX_LINE_LEN) { bad++; continue; }

        int printable = 1;
        for (size_t i = ls; i < le; i++) {
            unsigned char c = (unsigned char)text[i];
            if ((c < 0x20 && c != '\t') || c == 0x7F) { printable = 0; break; }
        }
        if (!printable) { bad++; continue; }

        if (text[ls] == '[') {
            if (text[le - 1] != ']' || !ident_ok(text + ls + 1, (int)(le - ls - 2))) {
                bad++;
                section[0] = '\0';                        /* keys under it are skipped too */
                continue;
            }
            int n = (int)(le - ls - 2);
            for (int i = 0; i < n; i++) section[i] = text[ls + 1 + (size_t)i];
            section[n] = '\0';
            continue;
        }
        size_t eq = ls;
        while (eq < le && text[eq] != '=') eq++;
        if (eq == le || !section[0]) { bad++; continue; }
        size_t ke = eq;
        while (ke > ls && (text[ke - 1] == ' ' || text[ke - 1] == '\t')) ke--;
        size_t vs = eq + 1;
        while (vs < le && (text[vs] == ' ' || text[vs] == '\t')) vs++;
        if (!ident_ok(text + ls, (int)(ke - ls)) || le - vs >= NXC_MAX_VALUE_LEN) { bad++; continue; }
        char key[NXC_MAX_KEY_LEN], val[NXC_MAX_VALUE_LEN];
        for (size_t i = ls; i < ke; i++) key[i - ls] = text[i];
        key[ke - ls] = '\0';
        size_t vn = 0;
        for (size_t i = vs; i < le; i++) {
            char c = text[i];
            val[vn++] = c == '\t' ? ' ' : c;
        }
        val[vn] = '\0';
        if (nxc_set_string(config, section, key, val) != 0) bad++;
    }
    return bad;
}

nxc_config_t* nxc_config_load(const char *path) {
    if (!path || !path[0] || nxc_strlen(path) >= (int)sizeof(g_configs[0].filepath)) return NULL;
    for (int i = 0; i < g_config_count; i++) {
        if (nxc_strcmp(g_configs[i].filepath, path) == 0) return &g_configs[i];
    }
    if (g_config_count >= NXC_MAX_FILES) {
        nxc_log("ERROR: too many config files open; refused ", path);
        return NULL;
    }

    nxc_config_t *config = &g_configs[g_config_count++];
    nxc_strcpy(config->filepath, path, (int)sizeof(config->filepath));
    load_defaults(config);
    config->loaded_from_disk = 0;
    config->save_blocked = 0;

    size_t len = 0;
    int rc = nxsec_file_read(path, g_cfg_io, NXC_MAX_FILE_BYTES, &len);
    if (rc == NXSEC_IO_NOT_FOUND) {
        nxc_log("no file yet, using defaults: ", path);
    } else if (rc == NXSEC_IO_TOO_LARGE) {
        nxc_log("ERROR: file is larger than the limit, using defaults (saving off): ", path);
        config->save_blocked = 1;
    } else if (rc != NXSEC_IO_OK) {
        nxc_log("ERROR: could not read, using defaults (saving off): ", path);
        config->save_blocked = 1;
    } else {
        int bad = nxc_config_parse(config, g_cfg_io, len);
        config->modified = 0;
        config->loaded_from_disk = 1;
        if (bad > 0) {
            char n[16];
            int k = 0, v = bad;
            char tmp[16];
            do { tmp[k++] = (char)('0' + v % 10); v /= 10; } while (v && k < 10);
            int j = 0;
            while (k > 0) n[j++] = tmp[--k];
            n[j] = '\0';
            nxc_log(path, " has malformed lines that were skipped:");
            nxc_log("  skipped lines: ", n);
        } else {
            nxc_log("loaded ", path);
        }
    }
    return config;
}

int nxc_config_serialize(const nxc_config_t *config, char *out, size_t cap, size_t *len) {
    if (!config || !out || !len || cap < 2) return -1;
    size_t n = 0;
    int overflow = 0;
#define PUT(str) do { const char *s_ = (str);                                   \
        while (*s_) { if (n + 1 >= cap) { overflow = 1; break; } out[n++] = *s_++; } } while (0)
    PUT("# NeolyxOS settings. Written by the system; change them in System Settings.\n");
    for (int i = 0; i < config->section_count && !overflow; i++) {
        const nxc_section_t *sec = &config->sections[i];
        if (sec->entry_count == 0) continue;
        PUT("\n[");
        PUT(sec->name);
        PUT("]\n");
        for (int k = 0; k < sec->entry_count && !overflow; k++) {
            PUT(sec->entries[k].key);
            PUT(" = ");
            PUT(sec->entries[k].value);
            PUT("\n");
        }
    }
#undef PUT
    out[n] = '\0';
    if (overflow) return -1;
    *len = n;
    return 0;
}

int nxc_config_save(nxc_config_t *config) {
    if (!config) return -1;
    if (config->save_blocked) {
        nxc_log("ERROR: not saved, the existing file could not be read: ", config->filepath);
        return -1;
    }
    size_t len = 0;
    if (nxc_config_serialize(config, g_cfg_io, sizeof(g_cfg_io), &len) != 0) {
        nxc_log("ERROR: settings do not fit the file size limit; not saved: ", config->filepath);
        return -1;
    }
    if (nxsec_file_write(config->filepath, g_cfg_io, len) != NXSEC_IO_OK) {
        nxc_log("ERROR: could not save ", config->filepath);
        return -1;
    }
    config->modified = 0;
    config->loaded_from_disk = 1;
    return 0;
}

void nxc_free(nxc_config_t *config) {
    /* Handles are shared and live for the whole session. */
    (void)config;
}

/* ============ Getters ============ */

static nxc_section_t* find_section(nxc_config_t *config, const char *section) {
    for (int i = 0; i < config->section_count; i++) {
        if (nxc_strcmp(config->sections[i].name, section) == 0) {
            return &config->sections[i];
        }
    }
    return NULL;
}

static nxc_entry_t* find_entry(nxc_section_t *sec, const char *key) {
    for (int i = 0; i < sec->entry_count; i++) {
        if (nxc_strcmp(sec->entries[i].key, key) == 0) {
            return &sec->entries[i];
        }
    }
    return NULL;
}

const char* nxc_get_string(nxc_config_t *config, const char *section, 
                            const char *key, const char *default_val) {
    if (!config) return default_val;
    nxc_section_t *sec = find_section(config, section);
    if (!sec) return default_val;
    nxc_entry_t *entry = find_entry(sec, key);
    if (!entry) return default_val;
    return entry->value;
}

int nxc_get_int(nxc_config_t *config, const char *section, 
                const char *key, int default_val) {
    const char *val = nxc_get_string(config, section, key, NULL);
    if (!val) return default_val;
    return nxc_atoi(val);
}

int nxc_get_bool(nxc_config_t *config, const char *section, 
                 const char *key, int default_val) {
    const char *val = nxc_get_string(config, section, key, NULL);
    if (!val) return default_val;
    return (nxc_strcmp(val, "true") == 0 || nxc_strcmp(val, "1") == 0 ||
            nxc_strcmp(val, "yes") == 0);
}

uint32_t nxc_get_color(nxc_config_t *config, const char *section, 
                       const char *key, uint32_t default_val) {
    const char *val = nxc_get_string(config, section, key, NULL);
    if (!val) return default_val;
    return nxc_parse_hex(val);
}

/* ============ Setters ============ */

int nxc_set_string(nxc_config_t *config, const char *section, 
                   const char *key, const char *value) {
    if (!config || !section || !key) return -1;
    /* Anything that could break the file format is refused here, so a
     * saved file always parses back to the same values. */
    if (!ident_ok(section, nxc_strlen(section)) || !ident_ok(key, nxc_strlen(key)) || !value_ok(value))
        return -1;
    
    nxc_section_t *sec = find_section(config, section);
    if (!sec) {
        /* Create new section */
        if (config->section_count >= NXC_MAX_SECTIONS) return -1;
        sec = &config->sections[config->section_count++];
        nxc_strcpy(sec->name, section, NXC_MAX_KEY_LEN);
        sec->entry_count = 0;
    }
    
    nxc_entry_t *entry = find_entry(sec, key);
    if (!entry) {
        /* Create new entry */
        if (sec->entry_count >= NXC_MAX_KEYS) return -1;
        entry = &sec->entries[sec->entry_count++];
        nxc_strcpy(entry->key, key, NXC_MAX_KEY_LEN);
    }
    
    /* Stored without surrounding spaces, exactly as the parser will read
     * it back (" Jane Doe " is kept as "Jane Doe"). */
    int vs = 0, ve = nxc_strlen(value);
    while (vs < ve && value[vs] == ' ') vs++;
    while (ve > vs && value[ve - 1] == ' ') ve--;
    for (int i = vs; i < ve; i++) entry->value[i - vs] = value[i];
    entry->value[ve - vs] = '\0';
    config->modified = 1;
    return 0;
}

int nxc_set_int(nxc_config_t *config, const char *section, 
                const char *key, int value) {
    char buf[32];
    int i = 0;
    int v = value < 0 ? -value : value;
    if (value < 0) buf[i++] = '-';
    int start = i;
    do {
        buf[i++] = '0' + (v % 10);
        v /= 10;
    } while (v > 0);
    buf[i] = '\0';
    /* Reverse digits */
    for (int j = start; j < (start + i) / 2; j++) {
        char tmp = buf[j];
        buf[j] = buf[i - 1 - j + start];
        buf[i - 1 - j + start] = tmp;
    }
    return nxc_set_string(config, section, key, buf);
}

int nxc_set_bool(nxc_config_t *config, const char *section, 
                 const char *key, int value) {
    return nxc_set_string(config, section, key, value ? "true" : "false");
}

int nxc_set_color(nxc_config_t *config, const char *section, 
                  const char *key, uint32_t color) {
    char buf[12] = "0x";
    const char *hex = "0123456789ABCDEF";
    for (int i = 0; i < 8; i++) {
        buf[2 + i] = hex[(color >> (28 - i * 4)) & 0xF];
    }
    buf[10] = '\0';
    return nxc_set_string(config, section, key, buf);
}

/* ============ Desktop Settings Helpers ============ */

int nxc_load_desktop_settings(nxc_desktop_settings_t *settings) {
    if (!settings) return -1;
    
    nxc_config_t *config = nxc_config_load(NXC_USER_DEFAULTS);
    if (!config) return -1;
    
    /* Desktop section */
    nxc_strcpy(settings->theme, 
               nxc_get_string(config, "desktop", "theme", "dark"), 32);
    settings->accent_color = nxc_get_color(config, "desktop", "accent_color", 0xFF0000B4);
    nxc_strcpy(settings->wallpaper,
               nxc_get_string(config, "desktop", "wallpaper", ""), 256);
    nxc_strcpy(settings->dock_position,
               nxc_get_string(config, "desktop", "dock_position", "bottom"), 16);
    settings->menubar_transparent = nxc_get_bool(config, "desktop", "menubar_transparency", 1);
    
    /* Dock section */
    settings->dock_icon_size = nxc_get_int(config, "dock", "icon_size", 48);
    settings->dock_autohide = nxc_get_bool(config, "dock", "autohide", 0);
    settings->dock_magnification = nxc_get_bool(config, "dock", "magnification", 0);
    nxc_strcpy(settings->minimize_effect,
               nxc_get_string(config, "dock", "minimize_effect", "scale"), 16);
    settings->bounce_on_launch = nxc_get_bool(config, "dock", "bounce_on_launch", 1);
    
    /* Window section */
    settings->animations_enabled = nxc_get_bool(config, "window", "animations_enabled", 1);
    nxc_strcpy(settings->animation_speed,
               nxc_get_string(config, "window", "animation_speed", "normal"), 16);
    settings->snap_enabled = nxc_get_bool(config, "window", "snap_enabled", 1);
    
    /* Mouse section */
    settings->cursor_speed = nxc_get_int(config, "mouse", "tracking_speed", 5);
    settings->natural_scrolling = nxc_get_bool(config, "mouse", "natural_scrolling", 0);
    nxc_strcpy(settings->cursor_size,
               nxc_get_string(config, "mouse", "cursor_size", "normal"), 16);
    
    return 0;
}

int nxc_save_desktop_settings(const nxc_desktop_settings_t *settings) {
    if (!settings) return -1;
    
    nxc_config_t *config = nxc_config_load(NXC_USER_DEFAULTS);
    if (!config) return -1;
    
    /* Desktop section */
    nxc_set_string(config, "desktop", "theme", settings->theme);
    nxc_set_color(config, "desktop", "accent_color", settings->accent_color);
    nxc_set_string(config, "desktop", "wallpaper", settings->wallpaper);
    nxc_set_string(config, "desktop", "dock_position", settings->dock_position);
    nxc_set_bool(config, "desktop", "menubar_transparency", settings->menubar_transparent);
    
    /* Dock section */
    nxc_set_int(config, "dock", "icon_size", settings->dock_icon_size);
    nxc_set_bool(config, "dock", "autohide", settings->dock_autohide);
    nxc_set_bool(config, "dock", "magnification", settings->dock_magnification);
    nxc_set_string(config, "dock", "minimize_effect", settings->minimize_effect);
    nxc_set_bool(config, "dock", "bounce_on_launch", settings->bounce_on_launch);
    
    /* Window section */
    nxc_set_bool(config, "window", "animations_enabled", settings->animations_enabled);
    nxc_set_string(config, "window", "animation_speed", settings->animation_speed);
    nxc_set_bool(config, "window", "snap_enabled", settings->snap_enabled);
    
    return nxc_config_save(config);
}

void nxc_apply_desktop_settings(const nxc_desktop_settings_t *settings) {
    /* TODO: Publish events to components when event bus is implemented */
    (void)settings;
}
