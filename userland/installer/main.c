#include "main_internal.h"

static const char *k_keymaps[][2] = {
    {"us", "US English"},
    {"uk", "UK English"},
    {"de", "German"},
    {"fr", "French"},
    {"es", "Spanish"},
    {"it", "Italian"},
    {"se", "Swedish"},
    {"no", "Norwegian"},
    {"tr", "Turkish (Q)"},
};

void pick_keymap(installer_cfg_t *cfg) {
    int count = (int)(sizeof(k_keymaps) / sizeof(k_keymaps[0]));
    int sel = 0;
    for (int i = 0; i < count; i++) {
        if (strcmp(cfg->keymap, k_keymaps[i][0]) == 0) {
            sel = i;
            break;
        }
    }

    int w = g_term_cols - 4;
    if (w > 40) w = 40;
    int h = count + 4;
    while (1) {
        int x = (g_term_cols - w) / 2;
        int y = (g_term_rows - h) / 2;
        tui_draw_chrome("Keyboard Layout", "Up/Down/j/k: Move   Enter: Select   Esc: Back");
        tui_draw_box(y, x, h, w, "Select Keymap", C_BORDER, C_PANEL);

        for (int i = 0; i < count; i++) {
            bool active = (i == sel);
            uint8_t bg = active ? C_SEL_BG : C_PANEL;
            uint8_t fg = active ? C_SEL_FG : C_TEXT;
            tui_fill_rect(y + 2 + i, x + 2, 1, w - 4, fg, bg, ' ');
            tui_printf(y + 2 + i, x + 4, fg, bg, active ? 1 : 0, "%-6s  %s", k_keymaps[i][0], k_keymaps[i][1]);
        }
        tui_flush();

        int k = tui_read_key();
        if (k == KEY_ESC) return;
        if (k == KEY_UP || k == 'k') sel = (sel - 1 + count) % count;
        else if (k == KEY_DOWN || k == 'j') sel = (sel + 1) % count;
        else if (k == KEY_ENTER) {
            snprintf(cfg->keymap, sizeof(cfg->keymap), "%s", k_keymaps[sel][0]);
            return;
        }
    }
}

void pick_network(installer_cfg_t *cfg) {
    int sel = cfg->enable_dhcp ? 0 : 1;
    int w = g_term_cols - 4;
    if (w > 58) w = 58;
    int h = 6;
    while (1) {
        int x = (g_term_cols - w) / 2;
        int y = (g_term_rows - h) / 2;
        tui_draw_chrome("Network", "Up/Down: Move   Enter: Select   Esc: Back");
        tui_draw_box(y, x, h, w, "Network Configuration", C_BORDER, C_PANEL);

        const char *opts[2] = {
            "Automatic (DHCP) - configure wired interfaces on boot",
            "Manual           - leave network unconfigured",
        };
        for (int i = 0; i < 2; i++) {
            bool active = (i == sel);
            uint8_t bg = active ? C_SEL_BG : C_PANEL;
            uint8_t fg = active ? C_SEL_FG : C_TEXT;
            tui_fill_rect(y + 2 + i, x + 2, 1, w - 4, fg, bg, ' ');
            tui_put_str_n(y + 2 + i, x + 3, w - 6, fg, bg, active ? 1 : 0, opts[i]);
        }
        tui_flush();

        int k = tui_read_key();
        if (k == KEY_ESC) return;
        if (k == KEY_UP || k == KEY_DOWN || k == 'j' || k == 'k') sel = !sel;
        else if (k == KEY_ENTER) {
            cfg->enable_dhcp = (sel == 0);
            return;
        }
    }
}

#define MAX_TZ_COUNTRIES 320
#define MAX_TZ_ZONES     700

typedef struct {
    char code[8];
    char name[64];
} tz_country_t;

typedef struct {
    char cc[8];
    char tz[64];
    char comment[80];
} tz_zone_t;

static bool ci_contains(const char *hay, const char *needle) {
    if (!needle || !needle[0]) return true;
    if (!hay) return false;
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i] &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            i++;
        }
        if (i == nlen) return true;
    }
    return false;
}

static int cmp_tz_country(const void *a, const void *b) {
    const tz_country_t *ca = (const tz_country_t *)a;
    const tz_country_t *cb = (const tz_country_t *)b;
    return strcasecmp(ca->name, cb->name);
}

static void tz_trim_eol(char *s) {
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == '\n' || s[len - 1] == '\r')) {
        s[--len] = '\0';
    }
}

static void add_tz_fallback(tz_country_t *countries, int *n_c,
                            tz_zone_t *zones, int *n_z) {
    static const struct { const char *cc; const char *name; const char *tz; const char *desc; } fb[] = {
        {"AU", "Australia",      "Australia/Sydney",    "Eastern Australia"},
        {"BR", "Brazil",         "America/Sao_Paulo",   "Southeast Brazil"},
        {"CA", "Canada",         "America/Toronto",     "Eastern Time"},
        {"CN", "China",          "Asia/Shanghai",       "Beijing Time"},
        {"DE", "Germany",        "Europe/Berlin",       ""},
        {"ES", "Spain",          "Europe/Madrid",       ""},
        {"FR", "France",         "Europe/Paris",        ""},
        {"GB", "United Kingdom", "Europe/London",       ""},
        {"IN", "India",          "Asia/Kolkata",        ""},
        {"IT", "Italy",          "Europe/Rome",         ""},
        {"JP", "Japan",          "Asia/Tokyo",          ""},
        {"KR", "South Korea",    "Asia/Seoul",          ""},
        {"NL", "Netherlands",    "Europe/Amsterdam",    ""},
        {"NO", "Norway",         "Europe/Oslo",         ""},
        {"PL", "Poland",         "Europe/Warsaw",       ""},
        {"SE", "Sweden",         "Europe/Stockholm",    ""},
        {"TR", "Turkey",         "Europe/Istanbul",     ""},
        {"US", "United States",  "America/New_York",    "Eastern Time"},
        {"US", "United States",  "America/Chicago",     "Central Time"},
        {"US", "United States",  "America/Denver",      "Mountain Time"},
        {"US", "United States",  "America/Los_Angeles", "Pacific Time"},
    };
    for (size_t i = 0; i < sizeof(fb) / sizeof(fb[0]); i++) {
        bool have_c = false;
        for (int j = 0; j < *n_c; j++) {
            if (strcmp(countries[j].code, fb[i].cc) == 0) {
                have_c = true;
                break;
            }
        }
        if (!have_c && *n_c < MAX_TZ_COUNTRIES) {
            snprintf(countries[*n_c].code, sizeof(countries[*n_c].code), "%s", fb[i].cc);
            snprintf(countries[*n_c].name, sizeof(countries[*n_c].name), "%s", fb[i].name);
            (*n_c)++;
        }
        if (*n_z < MAX_TZ_ZONES) {
            snprintf(zones[*n_z].cc, sizeof(zones[*n_z].cc), "%s", fb[i].cc);
            snprintf(zones[*n_z].tz, sizeof(zones[*n_z].tz), "%s", fb[i].tz);
            snprintf(zones[*n_z].comment, sizeof(zones[*n_z].comment), "%s", fb[i].desc);
            (*n_z)++;
        }
    }
}

static void load_tz_database(tz_country_t *countries, int *n_countries,
                             tz_zone_t *zones, int *n_zones) {
    int nc = 0, nz = 0;
    snprintf(countries[nc].code, sizeof(countries[nc].code), "UTC");
    snprintf(countries[nc].name, sizeof(countries[nc].name), "UTC (Universal Time)");
    nc++;
    snprintf(zones[nz].cc, sizeof(zones[nz].cc), "UTC");
    snprintf(zones[nz].tz, sizeof(zones[nz].tz), "UTC");
    snprintf(zones[nz].comment, sizeof(zones[nz].comment), "Coordinated Universal Time");
    nz++;

    bool has_zoneinfo = (access("/usr/share/zoneinfo", F_OK) == 0);
    const char *ztab_path = (access("/usr/share/zoneinfo/zone.tab", R_OK) == 0)
                            ? "/usr/share/zoneinfo/zone.tab"
                            : "/usr/share/zoneinfo/zone1970.tab";
    FILE *zf = fopen(ztab_path, "r");
    FILE *cf = fopen("/usr/share/zoneinfo/iso3166.tab", "r");

    if (zf && cf) {
        char line[512];
        while (fgets(line, sizeof(line), zf) && nz < MAX_TZ_ZONES) {
            if (line[0] == '#' || line[0] == '\n' || line[0] == '\r') continue;
            tz_trim_eol(line);
            char *t1 = strchr(line, '\t');
            if (!t1) continue;
            *t1 = '\0';
            char *t2 = strchr(t1 + 1, '\t');
            if (!t2) continue;
            *t2 = '\0';
            char *tz_s = t2 + 1;
            char *t3 = strchr(tz_s, '\t');
            char *cmt_s = "";
            if (t3) {
                *t3 = '\0';
                cmt_s = t3 + 1;
            }
            if (!tz_s[0]) continue;
            if (has_zoneinfo) {
                char zpath[192];
                snprintf(zpath, sizeof(zpath), "/usr/share/zoneinfo/%s", tz_s);
                if (access(zpath, F_OK) != 0) continue;
            }
            char *cc_save = NULL;
            for (char *cc = strtok_r(line, ",", &cc_save); cc && nz < MAX_TZ_ZONES;
                 cc = strtok_r(NULL, ",", &cc_save)) {
                snprintf(zones[nz].cc, sizeof(zones[nz].cc), "%s", cc);
                snprintf(zones[nz].tz, sizeof(zones[nz].tz), "%s", tz_s);
                snprintf(zones[nz].comment, sizeof(zones[nz].comment), "%s", cmt_s);
                nz++;
            }
        }

        while (fgets(line, sizeof(line), cf) && nc < MAX_TZ_COUNTRIES) {
            if (line[0] == '#' || line[0] == '\n' || line[0] == '\r') continue;
            tz_trim_eol(line);
            char *tab = strchr(line, '\t');
            if (!tab) continue;
            *tab = '\0';
            const char *code = line;
            const char *name = tab + 1;
            if (!code[0] || !name[0]) continue;
            bool has_zone = false;
            for (int i = 1; i < nz; i++) {
                if (strcmp(zones[i].cc, code) == 0) {
                    has_zone = true;
                    break;
                }
            }
            if (!has_zone) continue;
            snprintf(countries[nc].code, sizeof(countries[nc].code), "%s", code);
            snprintf(countries[nc].name, sizeof(countries[nc].name), "%s", name);
            nc++;
        }
    }
    if (zf) fclose(zf);
    if (cf) fclose(cf);

    if (nc <= 1) {
        add_tz_fallback(countries, &nc, zones, &nz);
    }
    if (nc > 2) {
        qsort(countries + 1, (size_t)(nc - 1), sizeof(tz_country_t), cmp_tz_country);
    }
    *n_countries = nc;
    *n_zones = nz;
}

static bool pick_country_zone(installer_cfg_t *cfg, const tz_country_t *country,
                              const tz_zone_t *cz, int n_cz) {
    char filter[48] = {0};
    size_t flen = 0;
    int filtered[MAX_TZ_ZONES];
    int sel = 0, scroll = 0;

    for (int i = 0; i < n_cz; i++) {
        if (strcmp(cz[i].tz, cfg->timezone) == 0) {
            sel = i;
            break;
        }
    }

    while (1) {
        int nf = 0;
        for (int i = 0; i < n_cz && nf < MAX_TZ_ZONES; i++) {
            if (ci_contains(cz[i].tz, filter) || ci_contains(cz[i].comment, filter)) {
                filtered[nf++] = i;
            }
        }
        if (sel >= nf) sel = nf > 0 ? nf - 1 : 0;

        int w = g_term_cols - 4;
        if (w > 66) w = 66;
        int visible = nf > 0 ? nf : 1;
        if (visible > 10) visible = 10;
        if (g_term_rows > 10 && visible > g_term_rows - 10) visible = g_term_rows - 10;
        if (visible < 4) visible = 4;
        int h = visible + 6;
        int x = (g_term_cols - w) / 2;
        int y = (g_term_rows - h) / 2;

        if (sel < scroll) scroll = sel;
        if (sel >= scroll + visible) scroll = sel - visible + 1;
        if (scroll < 0) scroll = 0;

        tui_draw_chrome("Timezone", "Type: Filter   Up/Down: Move   Enter: Select   Esc: Back");
        char title[96];
        snprintf(title, sizeof(title), "Select Timezone - %s", country->name);
        tui_draw_box(y, x, h, w, title, C_BORDER, C_PANEL);

        tui_put_str(y + 2, x + 3, C_MUTED, C_PANEL, 0, "Filter:");
        tui_draw_input(y + 2, x + 11, w - 14, filter, true, false);

        if (nf == 0) {
            tui_put_str(y + 4, x + 4, C_WARN, C_PANEL, 0, "No matching timezones.");
        } else {
            for (int r = 0; r < visible && scroll + r < nf; r++) {
                int zi = filtered[scroll + r];
                bool active = (scroll + r == sel);
                uint8_t bg = active ? C_SEL_BG : C_PANEL;
                uint8_t fg = active ? C_SEL_FG : C_TEXT;
                tui_fill_rect(y + 4 + r, x + 2, 1, w - 4, fg, bg, ' ');
                if (cz[zi].comment[0]) {
                    tui_printf(y + 4 + r, x + 4, fg, bg, active ? 1 : 0,
                               "%-30.30s  %.*s", cz[zi].tz, w - 38, cz[zi].comment);
                } else {
                    tui_put_str_n(y + 4 + r, x + 4, w - 8, fg, bg, active ? 1 : 0, cz[zi].tz);
                }
            }
        }
        tui_printf(y + h - 2, x + 3, C_MUTED, C_PANEL, 0,
                   "%d matching zone(s)   Current: %s", nf, cfg->timezone);
        tui_flush();

        int k = tui_read_key();
        if (k == KEY_ESC) {
            if (flen > 0) {
                flen = 0;
                filter[0] = '\0';
                sel = scroll = 0;
                continue;
            }
            return false;
        }
        if (k == KEY_UP && nf > 0) sel = (sel - 1 + nf) % nf;
        else if (k == KEY_DOWN && nf > 0) sel = (sel + 1) % nf;
        else if (k == KEY_LEFT && nf > 0) { sel -= visible; if (sel < 0) sel = 0; }
        else if (k == KEY_RIGHT && nf > 0) { sel += visible; if (sel >= nf) sel = nf - 1; }
        else if (k == KEY_BACKSPACE) {
            if (flen > 0) { filter[--flen] = '\0'; sel = scroll = 0; }
        } else if (k == 0x15) {
            flen = 0; filter[0] = '\0'; sel = scroll = 0;
        } else if (k >= 32 && k < 127 && flen + 1 < sizeof(filter)) {
            filter[flen++] = (char)k;
            filter[flen] = '\0';
            sel = scroll = 0;
        } else if (k == KEY_ENTER && nf > 0) {
            snprintf(cfg->timezone, sizeof(cfg->timezone), "%s", cz[filtered[sel]].tz);
            return true;
        }
    }
}

void pick_timezone(installer_cfg_t *cfg) {
    tz_country_t *countries = calloc(MAX_TZ_COUNTRIES, sizeof(tz_country_t));
    tz_zone_t *zones = calloc(MAX_TZ_ZONES, sizeof(tz_zone_t));
    int *filtered = calloc(MAX_TZ_COUNTRIES, sizeof(int));
    if (!countries || !zones || !filtered) {
        free(countries);
        free(zones);
        free(filtered);
        return;
    }

    int n_countries = 0, n_zones = 0;
    load_tz_database(countries, &n_countries, zones, &n_zones);

    int sel = 0, scroll = 0;
    for (int i = 0; i < n_zones; i++) {
        if (strcmp(zones[i].tz, cfg->timezone) == 0) {
            for (int c = 0; c < n_countries; c++) {
                if (strcmp(countries[c].code, zones[i].cc) == 0) {
                    sel = c;
                    break;
                }
            }
            break;
        }
    }

    char filter[48] = {0};
    size_t flen = 0;

    while (1) {
        int nf = 0;
        for (int i = 0; i < n_countries; i++) {
            if (ci_contains(countries[i].name, filter) || ci_contains(countries[i].code, filter)) {
                filtered[nf++] = i;
            }
        }
        if (sel >= nf) sel = nf > 0 ? nf - 1 : 0;

        int w = g_term_cols - 4;
        if (w > 56) w = 56;
        int visible = 11;
        if (g_term_rows > 10 && visible > g_term_rows - 10) visible = g_term_rows - 10;
        if (visible < 5) visible = 5;
        int h = visible + 6;
        int x = (g_term_cols - w) / 2;
        int y = (g_term_rows - h) / 2;

        if (sel < scroll) scroll = sel;
        if (sel >= scroll + visible) scroll = sel - visible + 1;
        if (scroll < 0) scroll = 0;

        tui_draw_chrome("Timezone", "Type: Search Country   Up/Down: Move   Left/Right: Page   Enter: Select   Esc: Back");
        tui_draw_box(y, x, h, w, "Select Country for Timezone", C_BORDER, C_PANEL);

        tui_put_str(y + 2, x + 3, C_MUTED, C_PANEL, 0, "Search:");
        tui_draw_input(y + 2, x + 11, w - 14, filter, true, false);

        if (nf == 0) {
            tui_put_str(y + 4, x + 4, C_WARN, C_PANEL, 0, "No matching countries.");
        } else {
            for (int r = 0; r < visible && scroll + r < nf; r++) {
                int ci = filtered[scroll + r];
                bool active = (scroll + r == sel);
                uint8_t bg = active ? C_SEL_BG : C_PANEL;
                uint8_t fg = active ? C_SEL_FG : C_TEXT;
                tui_fill_rect(y + 4 + r, x + 2, 1, w - 4, fg, bg, ' ');
                tui_printf(y + 4 + r, x + 4, fg, bg, active ? 1 : 0,
                           "%-*.*s  (%s)", w - 14, w - 14, countries[ci].name, countries[ci].code);
            }
        }
        tui_printf(y + h - 2, x + 3, C_MUTED, C_PANEL, 0,
                   "%d/%d countries   Current: %s", nf, n_countries, cfg->timezone);
        tui_flush();

        int k = tui_read_key();
        if (k == KEY_ESC) {
            if (flen > 0) {
                flen = 0;
                filter[0] = '\0';
                sel = scroll = 0;
                continue;
            }
            break;
        }
        if (k == KEY_UP && nf > 0) sel = (sel - 1 + nf) % nf;
        else if (k == KEY_DOWN && nf > 0) sel = (sel + 1) % nf;
        else if (k == KEY_LEFT && nf > 0) { sel -= visible; if (sel < 0) sel = 0; }
        else if (k == KEY_RIGHT && nf > 0) { sel += visible; if (sel >= nf) sel = nf - 1; }
        else if (k == KEY_BACKSPACE) {
            if (flen > 0) { filter[--flen] = '\0'; sel = scroll = 0; }
        } else if (k == 0x15) {
            flen = 0; filter[0] = '\0'; sel = scroll = 0;
        } else if (k >= 32 && k < 127 && flen + 1 < sizeof(filter)) {
            filter[flen++] = (char)k;
            filter[flen] = '\0';
            sel = scroll = 0;
        } else if (k == KEY_ENTER && nf > 0) {
            const tz_country_t *chosen = &countries[filtered[sel]];
            tz_zone_t cz[MAX_TZ_ZONES];
            int n_cz = 0;
            for (int i = 0; i < n_zones && n_cz < MAX_TZ_ZONES; i++) {
                if (strcmp(zones[i].cc, chosen->code) == 0) {
                    cz[n_cz++] = zones[i];
                }
            }
            if (n_cz == 1) {
                snprintf(cfg->timezone, sizeof(cfg->timezone), "%s", cz[0].tz);
                break;
            }
            if (n_cz > 1 && pick_country_zone(cfg, chosen, cz, n_cz)) {
                break;
            }
        }
    }

    free(countries);
    free(zones);
    free(filtered);
}

bool parse_size_mib(const char *s, uint64_t *out_mib) {
    if (!s || !s[0]) return false;
    while (*s == ' ') s++;
    if (strcasecmp(s, "rest") == 0 || strcmp(s, "0") == 0) {
        *out_mib = 0;
        return true;
    }
    char *end = NULL;
    unsigned long long val = strtoull(s, &end, 10);
    if (end == s || val == 0) return false;
    while (*end == ' ') end++;
    if (*end == 'G' || *end == 'g') {
        *out_mib = (uint64_t)val * 1024ULL;
        return true;
    }
    if (*end == 'M' || *end == 'm' || *end == '\0') {
        *out_mib = (uint64_t)val;
        return true;
    }
    return false;
}

static void edit_single_part(part_entry_t *p) {
    char sz_buf[32];
    if (p->size_mib == 0) snprintf(sz_buf, sizeof(sz_buf), "0");
    else if (p->size_mib >= 1024 && (p->size_mib % 1024) == 0) snprintf(sz_buf, sizeof(sz_buf), "%lluG", (unsigned long long)(p->size_mib / 1024));
    else snprintf(sz_buf, sizeof(sz_buf), "%lluM", (unsigned long long)p->size_mib);

    if (tui_prompt_text("Partition Size", "Size (e.g. 20G, 4096M, or 0 for remaining space):", sz_buf, sizeof(sz_buf), false, false)) {
        uint64_t mib = 0;
        if (parse_size_mib(sz_buf, &mib)) {
            p->size_mib = mib;
        } else {
            tui_modal_message("Invalid Size", "Use a number with optional M/G suffix, or 0 for remaining.", NULL, true);
        }
    }

    if (p->role != PART_ESP && p->role != PART_ROOT && p->fs != FS_SWAP) {
        char mnt[64];
        snprintf(mnt, sizeof(mnt), "%s", p->mountpoint);
        if (tui_prompt_text("Mountpoint", "Mountpoint (must start with '/', e.g. /home or /var):", mnt, sizeof(mnt), false, false)) {
            snprintf(p->mountpoint, sizeof(p->mountpoint), "%s", mnt);
        }
    }

    char lbl[32];
    snprintf(lbl, sizeof(lbl), "%s", p->label);
    if (tui_prompt_text("Partition Label", "GPT / filesystem label:", lbl, sizeof(lbl), false, false)) {
        snprintf(p->label, sizeof(p->label), "%s", lbl);
    }
}

static void add_partition_dialog(installer_cfg_t *cfg) {
    if (cfg->part_count >= MAX_PARTITIONS) {
        tui_modal_message("Maximum Partitions", "Up to 8 partitions are supported.", NULL, true);
        return;
    }

    const char *roles[] = {
        "/home      (ext4  - User home directories)",
        "/var       (ext4  - Variable & package data)",
        "swap       (swap  - Virtual memory / swap)",
        "Custom     (ext4  - Custom mountpoint)",
    };
    int sel = 0;
    int w = g_term_cols - 4;
    if (w > 52) w = 52;
    int h = 8;
    while (1) {
        int x = (g_term_cols - w) / 2;
        int y = (g_term_rows - h) / 2;
        tui_draw_chrome("Add Partition", "Up/Down: Move   Enter: Select   Esc: Cancel");
        tui_draw_box(y, x, h, w, "Choose Partition Role", C_BORDER, C_PANEL);
        for (int i = 0; i < 4; i++) {
            bool active = (i == sel);
            uint8_t bg = active ? C_SEL_BG : C_PANEL;
            uint8_t fg = active ? C_SEL_FG : C_TEXT;
            tui_fill_rect(y + 2 + i, x + 2, 1, w - 4, fg, bg, ' ');
            tui_put_str_n(y + 2 + i, x + 3, w - 6, fg, bg, active ? 1 : 0, roles[i]);
        }
        tui_flush();

        int k = tui_read_key();
        if (k == KEY_ESC) return;
        if (k == KEY_UP || k == 'k') sel = (sel + 3) % 4;
        else if (k == KEY_DOWN || k == 'j') sel = (sel + 1) % 4;
        else if (k == KEY_ENTER) break;
    }

    part_entry_t np;
    memset(&np, 0, sizeof(np));
    if (sel == 0) {
        np.role = PART_HOME;
        np.fs = FS_EXT4;
        snprintf(np.mountpoint, sizeof(np.mountpoint), "/home");
        snprintf(np.label, sizeof(np.label), "AvoryOS-Home");
        np.size_mib = 0;
    } else if (sel == 1) {
        np.role = PART_VAR;
        np.fs = FS_EXT4;
        snprintf(np.mountpoint, sizeof(np.mountpoint), "/var");
        snprintf(np.label, sizeof(np.label), "AvoryOS-Var");
        np.size_mib = 4096;
    } else if (sel == 2) {
        np.role = PART_SWAP;
        np.fs = FS_SWAP;
        snprintf(np.mountpoint, sizeof(np.mountpoint), "swap");
        snprintf(np.label, sizeof(np.label), "AvoryOS-Swap");
        np.size_mib = 2048;
    } else {
        np.role = PART_CUSTOM;
        np.fs = FS_EXT4;
        snprintf(np.mountpoint, sizeof(np.mountpoint), "/data");
        snprintf(np.label, sizeof(np.label), "AvoryOS-Data");
        np.size_mib = 4096;
        if (!tui_prompt_text("Custom Mountpoint", "Mountpoint (e.g. /data, /opt):", np.mountpoint, sizeof(np.mountpoint), false, false)) {
            return;
        }
    }

    char sz_buf[32];
    snprintf(sz_buf, sizeof(sz_buf), "%lluM", (unsigned long long)np.size_mib);
    if (np.size_mib == 0) snprintf(sz_buf, sizeof(sz_buf), "0");
    if (!tui_prompt_text("Partition Size", "Size (e.g. 20G, 4096M, or 0 for remaining space):", sz_buf, sizeof(sz_buf), false, false)) {
        return;
    }
    if (!parse_size_mib(sz_buf, &np.size_mib)) {
        tui_modal_message("Invalid Size", "Use a number with optional M/G suffix, or 0 for remaining.", NULL, true);
        return;
    }

    if (np.size_mib == 0) {
        for (int i = 0; i < cfg->part_count; i++) {
            if (cfg->parts[i].size_mib == 0) cfg->parts[i].size_mib = 4096;
        }
    }
    cfg->parts[cfg->part_count++] = np;
    cfg->part_scheme = SCHEME_CUSTOM;
}

void edit_partitions(installer_cfg_t *cfg, const disk_t *d) {
    if (cfg->part_count <= 0) {
        disks_init_preset(SCHEME_SINGLE_ROOT, d->size_bytes, cfg->parts, &cfg->part_count);
    }

    int sel = 0;
    uint64_t disk_mib = d->size_bytes / (1024ULL * 1024ULL);
    uint64_t usable_mib = (disk_mib > 2) ? (disk_mib - 2) : 0;

    while (1) {
        int w = g_term_cols - 4;
        if (w > 72) w = 72;
        int visible = cfg->part_count < 10 ? cfg->part_count : 10;
        if (visible < 4) visible = 4;
        int h = visible + 7;
        int x = (g_term_cols - w) / 2;
        int y = (g_term_rows - h) / 2;

        uint64_t fixed_mib = 0;
        bool has_fill = false;
        for (int i = 0; i < cfg->part_count; i++) {
            if (cfg->parts[i].size_mib == 0) has_fill = true;
            else fixed_mib += cfg->parts[i].size_mib;
        }
        uint64_t free_mib = has_fill ? 0 : ((usable_mib > fixed_mib) ? (usable_mib - fixed_mib) : 0);

        tui_draw_chrome("Partition Editor", "a: Add  e/Enter: Edit  d: Delete  f: Fill Rest  s: Save  Esc: Back");
        tui_draw_box(y, x, h, w, "Divide Target Disk", C_BORDER, C_PANEL);

        char disk_sz[24];
        disks_format_size(d->size_bytes, disk_sz, sizeof(disk_sz));
        tui_printf(y + 1, x + 3, C_ACCENT, C_PANEL, 1,
                   "Disk: %s (%s)   Fixed: %llu MiB   Free: %llu MiB%s",
                   d->dev_path, disk_sz, (unsigned long long)fixed_mib,
                   (unsigned long long)free_mib, has_fill ? " (auto)" : "");

        tui_put_str(y + 3, x + 3, C_MUTED, C_PANEL, 1,
                    "#   Mountpoint         FS      Label             Size");

        for (int i = 0; i < cfg->part_count && i < visible; i++) {
            part_entry_t *p = &cfg->parts[i];
            bool active = (i == sel);
            uint8_t bg = active ? C_SEL_BG : C_PANEL;
            uint8_t fg = active ? C_SEL_FG : C_TEXT;

            char sz_str[32];
            if (p->size_mib == 0) {
                uint64_t rem = (usable_mib > fixed_mib) ? (usable_mib - fixed_mib) : 0;
                snprintf(sz_str, sizeof(sz_str), "Rest (~%lluM)", (unsigned long long)rem);
            } else if (p->size_mib >= 1024 && (p->size_mib % 1024) == 0) {
                snprintf(sz_str, sizeof(sz_str), "%llu GiB", (unsigned long long)(p->size_mib / 1024));
            } else {
                snprintf(sz_str, sizeof(sz_str), "%llu MiB", (unsigned long long)p->size_mib);
            }

            tui_fill_rect(y + 4 + i, x + 2, 1, w - 4, fg, bg, ' ');
            tui_printf(y + 4 + i, x + 3, fg, bg, active ? 1 : 0,
                       "%-2d  %-17.17s  %-6s  %-16.16s  %s",
                       i + 1, p->mountpoint, disks_fs_name(p->fs), p->label, sz_str);
        }

        tui_put_str_n(y + h - 2, x + 3, w - 6, C_MUTED, C_PANEL, 0,
                      "Note: ESP (/boot/efi, >=128M) and Root (/) are required.");
        tui_flush();

        int k = tui_read_key();
        if (k == KEY_UP || k == 'k') {
            if (cfg->part_count > 0) sel = (sel - 1 + cfg->part_count) % cfg->part_count;
        } else if (k == KEY_DOWN || k == 'j') {
            if (cfg->part_count > 0) sel = (sel + 1) % cfg->part_count;
        } else if (k == 'a') {
            add_partition_dialog(cfg);
            if (sel >= cfg->part_count) sel = cfg->part_count - 1;
        } else if ((k == 'e' || k == KEY_ENTER) && cfg->part_count > 0) {
            edit_single_part(&cfg->parts[sel]);
            cfg->part_scheme = SCHEME_CUSTOM;
        } else if (k == 'd' && cfg->part_count > 1) {
            for (int i = sel; i < cfg->part_count - 1; i++) {
                cfg->parts[i] = cfg->parts[i + 1];
            }
            cfg->part_count--;
            if (sel >= cfg->part_count) sel = cfg->part_count - 1;
            cfg->part_scheme = SCHEME_CUSTOM;
        } else if (k == 'f' && cfg->part_count > 0) {
            for (int i = 0; i < cfg->part_count; i++) {
                if (i != sel && cfg->parts[i].size_mib == 0) cfg->parts[i].size_mib = 4096;
            }
            cfg->parts[sel].size_mib = 0;
            cfg->part_scheme = SCHEME_CUSTOM;
        } else if (k == 'r') {
            cfg->part_scheme = SCHEME_SINGLE_ROOT;
            disks_init_preset(SCHEME_SINGLE_ROOT, d->size_bytes, cfg->parts, &cfg->part_count);
            sel = 0;
        } else if (k == 's' || k == KEY_ESC) {
            char err[160] = {0};
            if (disks_validate_parts(cfg->parts, cfg->part_count, d->size_bytes, 0, true, err, sizeof(err))) {
                return;
            }
            if (k == KEY_ESC) {
                if (tui_modal_confirm("Invalid Layout", err, "Reset to default layout and exit?", true)) {
                    cfg->part_scheme = SCHEME_SINGLE_ROOT;
                    cfg->wipe_disk = true;
                    disks_init_preset(SCHEME_SINGLE_ROOT, d->size_bytes, cfg->parts, &cfg->part_count);
                    return;
                }
            } else {
                tui_modal_message("Invalid Partition Layout", err, NULL, true);
            }
        }
    }
}
