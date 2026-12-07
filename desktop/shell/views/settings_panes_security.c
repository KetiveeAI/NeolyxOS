/*
 * NeolyxOS - System Settings: App Permissions, Passwords and Devices
 *
 * App Permissions edits the per-app policy store (nxpolicy.h): pick an
 * app, then set each permission to Allow, Ask or Deny. Each row says
 * whether something checks that permission today; the rest are stored and
 * take effect when the system can check them (see
 * docs/desktop/proposals/devices-policy-passwords.md).
 *
 * Passwords edits the password rules every new password is checked
 * against (nxpassword.h) and offers a generator that draws from the
 * kernel's random generator. Rules are stored in the "passwords" section
 * of the user config and applied at desktop start (desktop_policy_init).
 *
 * Devices lists only what the desktop can read today (display, processor,
 * memory, network adapters) and says plainly which device classes the
 * kernel does not report yet.
 *
 * Copyright (c) 2025 KetiveeAI
 */

#include "settings_internal.h"
#include "nxpolicy.h"
#include "nxpassword.h"
#include "nxsec_platform.h"
#include "nxnet.h"

/* ============ App Permissions ============ */

static char g_app_sel_id[NXPOLICY_ID_MAX];  /* selected app, by id: the list can shrink */
static int g_policy_err;       /* last change result shown under the card */

static const char *class_name(nxpolicy_class_t cls) {
    switch (cls) {
        case NXPOLICY_CLASS_SYSTEM_VIEW: return "Part of the system";
        case NXPOLICY_CLASS_BUILTIN_APP: return "Built-in app";
        default:                         return "Other app";
    }
}

static void build_apps(sui_t *ui) {
    const nxui_theme_t *th = nxui_theme();
    sui_header(ui, "apps", "App Permissions",
               "Choose what each app may do. Ask is treated as Deny until the system can show a prompt.");

    int count = nxpolicy_app_count();
    if (count <= 0) {
        sui_card_begin(ui);
        sui_status(ui, "Apps", "None registered", th->text_tertiary);
        sui_card_end(ui);
        return;
    }
    int g_app_sel = 0;
    for (int i = 0; i < count; i++) {
        nxpolicy_app_info_t info;
        if (nxpolicy_app_at(i, &info) == NXPOLICY_OK && sx_streq(info.id, g_app_sel_id)) { g_app_sel = i; break; }
    }

    int load_rc = 0;
    if (nxpolicy_loaded(&load_rc) && load_rc < 0) {
        sui_card_begin(ui);
        int unreadable = load_rc == NXPOLICY_ERR_IO || load_rc == NXPOLICY_ERR_SIZE;
        sui_status(ui, "Stored permissions", unreadable ? "Unreadable" : "Damaged", th->destructive);
        sui_card_end(ui);
        sui_note(ui, unreadable
                     ? "The permissions file could not be read, so every app is on its defaults. "
                       "It is left as it is: changes made now last until restart."
                     : "The permissions file is damaged, so every app is on its defaults. "
                       "Changing a permission writes a new file.");
    }

    sui_section(ui, "Apps");
    sui_card_begin(ui);
    for (int i = 0; i < count; i++) {
        nxpolicy_app_info_t info;
        if (nxpolicy_app_at(i, &info) != NXPOLICY_OK) continue;
        char detail[96], n[12];
        detail[0] = '\0';
        sx_strcpy(detail, class_name(info.cls), (int)sizeof(detail));
        if (!info.registered) sx_strcat(detail, ", not installed", (int)sizeof(detail));
        if (info.overrides > 0) {
            sx_strcat(detail, ", ", (int)sizeof(detail));
            sx_strcat(detail, sx_itoa(info.overrides, n, (int)sizeof(n)), (int)sizeof(detail));
            sx_strcat(detail, info.overrides == 1 ? " change" : " changes", (int)sizeof(detail));
        }
        int sel = i == g_app_sel;
        if (sui_button_row(ui, info.name, detail, sel ? "Selected" : "Choose",
                           sel ? NXGLASS_BUTTON_PRIMARY : NXGLASS_BUTTON_DEFAULT, 1)) {
            g_app_sel = i;
            sx_strcpy(g_app_sel_id, info.id, (int)sizeof(g_app_sel_id));
            g_policy_err = 0;
        }
    }
    sui_card_end(ui);

    nxpolicy_app_info_t app;
    if (nxpolicy_app_at(g_app_sel, &app) != NXPOLICY_OK) return;

    sui_section(ui, app.name);
    sui_card_begin(ui);
    sui_info(ui, "App", app.id);
    if (app.cls == NXPOLICY_CLASS_SYSTEM_VIEW) {
        sui_status(ui, "Permissions", "Always allowed", th->text_secondary);
        sui_card_end(ui);
        sui_note(ui, "This part of the system runs inside the desktop, so a permission cannot restrict it.");
    } else {
        static const char *const states[3] = { "Allow", "Ask", "Deny" };
        for (int k = 0; k < NXPERM_COUNT; k++) {
            nxpolicy_perm_t perm = (nxpolicy_perm_t)k;
            int st = (int)nxpolicy_query(app.id, perm);
            char label[64];
            sx_strcpy(label, nxpolicy_perm_title(perm), (int)sizeof(label));
            if (nxpolicy_enforcer(perm) == NXPOLICY_ENFORCER_NONE) sx_strcat(label, " *", (int)sizeof(label));
            if (sui_segmented(ui, label, states, 3, &st)) {
                g_policy_err = nxpolicy_set(app.id, perm, (nxpolicy_state_t)st);
            }
        }
        int has_changes = app.overrides > 0;
        if (sui_button_row(ui, "Reset this app", "Every permission back to its default", "Reset",
                           NXGLASS_BUTTON_DEFAULT, has_changes)) {
            g_policy_err = nxpolicy_reset_app(app.id);
        }
        sui_card_end(ui);
        if (g_policy_err == NXPOLICY_ERR_IO)
            sui_note(ui, "The change applies now but could not be saved; it lasts until restart.");
        else if (g_policy_err != NXPOLICY_OK)
            sui_note(ui, "That change was refused. The system log has the reason.");
        sui_note(ui, "* Stored, but nothing checks this permission yet. Opening other apps and files is checked "
                     "by the window server today.");
    }

    sui_section(ui, "Recently refused");
    sui_card_begin(ui);
    int nd = nxpolicy_denial_count();
    if (nd == 0) {
        sui_info(ui, "Nothing refused since startup", NULL);
    } else {
        for (int i = 0; i < nd && i < 8; i++) {
            nxpolicy_denial_t d;
            if (nxpolicy_denial_at(i, &d) != NXPOLICY_OK) continue;
            char value[96], n[12];
            sx_strcpy(value, nxpolicy_perm_title(d.perm), (int)sizeof(value));
            if (d.count > 1) {
                sx_strcat(value, " (", (int)sizeof(value));
                sx_strcat(value, sx_itoa(d.count, n, (int)sizeof(n)), (int)sizeof(value));
                sx_strcat(value, " times)", (int)sizeof(value));
            }
            sui_info(ui, d.id, value);
        }
        if (sui_button_row(ui, "Clear this list", NULL, "Clear", NXGLASS_BUTTON_DEFAULT, 1))
            nxpolicy_clear_denials();
    }
    sui_card_end(ui);
}

SUI_DEFINE_PANE(settings_pane_apps, "apps", "App Permissions", build_apps);

/* ============ Passwords ============ */

static const int  k_minlen[]       = { 8, 10, 12, 14, 16 };
static const char *const k_minlen_l[] = { "8", "10", "12", "14", "16" };
static const int  k_attempts[]     = { 3, 5, 10 };
static const char *const k_attempts_l[] = { "3", "5", "10" };
static const int  k_lock[]         = { 0, 1, 5, 15, 60 };
static const char *const k_lock_l[] = { "Never", "1 min", "5 min", "15 min", "1 hour" };

static const int  k_genlen[]       = { 12, 16, 24, 32 };
static const char *const k_genlen_l[] = { "12", "16", "24", "32" };

static int index_of(const int *v, int n, int x, int def) {
    for (int i = 0; i < n; i++) if (v[i] == x) return i;
    return def;
}

static char g_generated[NXPW_GEN_MAX_LEN + 1];   /* wiped by Hide and on leaving the page */
static int  g_gen_len_idx = 1;
static int  g_gen_symbols = 1;
static int  g_gen_error;

void settings_passwords_forget(void) {
    nxpw_wipe(g_generated, sizeof(g_generated));
    g_gen_error = 0;
}

static void apply_password_policy(const nxpw_policy_t *p) {
    if (nxpw_policy_set(p) != 0) {
        settings_log("passwords: rejected an out-of-range rule set; previous rules stay");
        return;
    }
    (void)sprefs_set_int("passwords", "min_length", p->min_length, NXPW_MIN_LENGTH_FLOOR, NXPW_MIN_LENGTH_CEIL);
    (void)sprefs_set_int("passwords", "max_failed_attempts", p->max_failed_attempts,
                         NXPW_ATTEMPTS_MIN, NXPW_ATTEMPTS_MAX);
    (void)sprefs_set_int("passwords", "auto_lock_minutes", p->auto_lock_minutes, 0, NXPW_AUTOLOCK_MAX_MIN);
}

static void build_passwords(sui_t *ui) {
    const nxui_theme_t *th = nxui_theme();
    sui_header(ui, "passwords", "Passwords",
               "Rules for new passwords on this computer, and a generator for strong ones.");

    nxpw_policy_t p = *nxpw_policy();
    /* -1 (nothing highlighted) when a stored value is not one of the choices */
    int ml = index_of(k_minlen, 5, p.min_length, -1);
    int at = index_of(k_attempts, 3, p.max_failed_attempts, -1);
    int lk = index_of(k_lock, 5, p.auto_lock_minutes, -1);
    int changed = 0;

    sui_section(ui, "Password rules");
    sui_card_begin(ui);
    if (sui_segmented(ui, "Minimum length", k_minlen_l, 5, &ml)) { p.min_length = k_minlen[ml]; changed = 1; }
    /* Always on (nxpassword.h): Setup has always enforced both. */
    sui_status(ui, "Require a mix", "Always on", th->text_secondary);
    sui_status(ui, "Refuse common passwords", "Always on", th->text_secondary);
    sui_card_end(ui);
    sui_note(ui, "Setup checks new account passwords against these rules.");

    sui_section(ui, "Lock and sign-in");
    sui_card_begin(ui);
    if (sui_segmented(ui, "Wrong passwords before a wait", k_attempts_l, 3, &at)) {
        p.max_failed_attempts = k_attempts[at];
        changed = 1;
    }
    if (sui_segmented(ui, "Lock after inactivity", k_lock_l, 5, &lk)) {
        p.auto_lock_minutes = k_lock[lk];
        changed = 1;
    }
    sui_card_end(ui);
    sui_note(ui, "Stored for the sign-in window. They take effect when accounts have passwords "
                 "(the account service is a proposal awaiting approval).");
    if (ml < 0 || at < 0 || lk < 0)
        sui_note(ui, "A stored value is not one of these choices (none is highlighted); "
                     "it applies until you pick one.");
    if (changed) apply_password_policy(&p);

    sui_section(ui, "Password generator");
    sui_card_begin(ui);
    (void)sui_segmented(ui, "Length", k_genlen_l, 4, &g_gen_len_idx);
    (void)sui_toggle(ui, "Include symbols", NULL, &g_gen_symbols);
    if (sui_button_row(ui, "New password", NULL, "Generate", NXGLASS_BUTTON_PRIMARY, 1)) {
        unsigned classes = NXPW_GEN_LOWER | NXPW_GEN_UPPER | NXPW_GEN_DIGITS;
        if (g_gen_symbols) classes |= NXPW_GEN_SYMBOLS;
        int rc = nxpw_generate(g_generated, sizeof(g_generated), (size_t)k_genlen[g_gen_len_idx], classes,
                               nxsec_random);
        g_gen_error = rc != 0;
        if (rc != 0) {
            g_generated[0] = '\0';
            settings_log("passwords: the generator could not get random bytes from the kernel");
        }
    }
    if (g_generated[0]) {
        nxc_rect_t blk = sui_block(ui, 40.0f);
        if (ui->pass == SUI_DRAW) {
            nxui_text(ui->c, NXUI_TEXT_BODY_MEDIUM, blk.x + 16.0f, blk.y + blk.h * 0.5f + 5.0f, g_generated,
                      th->text_primary, NULL);
        }
        int score = nxpw_strength(g_generated, (size_t)sx_strlen(g_generated), NULL, NULL);
        sui_status(ui, "Strength", nxpw_strength_label(score), score >= 3 ? th->success : th->warning);
        if (sui_button_row(ui, "Hide it", "Removes it from the screen and from memory (so does leaving this page)", "Hide",
                           NXGLASS_BUTTON_DEFAULT, 1)) {
            nxpw_wipe(g_generated, sizeof(g_generated));
        }
    } else if (g_gen_error) {
        sui_status(ui, "Generator", "Unavailable", th->destructive);
    }
    sui_card_end(ui);
    if (g_gen_error)
        sui_note(ui, "The kernel's random generator did not answer, so no password was made.");
    else
        sui_note(ui, "Made from the kernel's random generator. Nothing is stored; copy it by hand.");
}

SUI_DEFINE_PANE(settings_pane_passwords, "passwords", "Passwords", build_passwords);

/* ============ Devices ============ */

static void build_devices(sui_t *ui) {
    const nxui_theme_t *th = nxui_theme();
    sui_header(ui, "devices", "Devices",
               "Hardware this computer reports to the desktop.");
    char v[96], n[24];

    sui_section(ui, "Display");
    sui_card_begin(ui);
    uint32_t w = 0, h = 0, bpp = 0;
    if (settings_sys_display(&w, &h, &bpp) == 0) {
        v[0] = '\0';
        sx_strcat(v, sx_itoa(w, n, (int)sizeof(n)), (int)sizeof(v));
        sx_strcat(v, " x ", (int)sizeof(v));
        sx_strcat(v, sx_itoa(h, n, (int)sizeof(n)), (int)sizeof(v));
        sx_strcat(v, ", ", (int)sizeof(v));
        sx_strcat(v, sx_itoa(bpp, n, (int)sizeof(n)), (int)sizeof(v));
        sx_strcat(v, "-bit", (int)sizeof(v));
        sui_info(ui, "Built-in framebuffer", v);
    } else {
        sui_status(ui, "Display", "Not reported", th->text_tertiary);
    }
    sui_card_end(ui);

    sui_section(ui, "Processor and memory");
    sui_card_begin(ui);
    if (settings_sys_cpu_brand(v, (int)sizeof(v)) == 0 && v[0]) sui_info(ui, "Processor", v);
    else sui_status(ui, "Processor", "Not reported", th->text_tertiary);
    uint32_t logical = 0, cores = 0;
    if (settings_sys_cpu_topology(&logical, &cores) == 0 && logical > 0) {
        sx_join3(v, (int)sizeof(v), sx_itoa(logical, n, (int)sizeof(n)), " logical processors", NULL);
        sui_info(ui, "Threads", v);
    }
    uint64_t total = 0, used = 0;
    if (settings_sys_memory(&total, &used) == 0 && total > 0) {
        settings_format_bytes(total, 0, v, (int)sizeof(v));
        sui_info(ui, "Memory", v);
    } else {
        sui_status(ui, "Memory", "Not reported", th->text_tertiary);
    }
    sui_card_end(ui);

    sui_section(ui, "Network adapters");
    sui_card_begin(ui);
    static int net_probed;
    if (!net_probed) { net_probed = 1; (void)nxnet_init(); }
    nxnet_interface_t ifs[NXNET_MAX_INTERFACES];
    uint32_t nif = 0;
    if (nxnet_interfaces(ifs, NXNET_MAX_INTERFACES, &nif) == NXNET_OK && nif > 0) {
        int shown = 0;
        for (uint32_t i = 0; i < nif; i++) {
            if (ifs[i].kind == NXNET_IF_LOOPBACK) continue;
            char mac[NXNET_MAC_STR_MAX];
            if (nxnet_mac_format(ifs[i].mac, mac, sizeof(mac)) != NXNET_OK) sx_strcpy(mac, "unknown", (int)sizeof(mac));
            sx_join3(v, (int)sizeof(v), ifs[i].kind == NXNET_IF_WIFI ? "Wi-Fi, " : "Ethernet, ", mac, NULL);
            if (ifs[i].link_up) sx_strcat(v, ", connected", (int)sizeof(v));
            sui_info(ui, ifs[i].name, v);
            shown++;
        }
        if (!shown) sui_info(ui, "No adapters", NULL);
    } else {
        sui_status(ui, "Network adapters", "Not reported", th->text_tertiary);
    }
    sui_card_end(ui);

    sui_section(ui, "Not reported yet");
    sui_card_begin(ui);
    sui_status(ui, "Keyboard and pointing devices", "No device list", th->text_tertiary);
    sui_status(ui, "Storage drives", "No device list", th->text_tertiary);
    sui_status(ui, "Sound", "No device list", th->text_tertiary);
    sui_status(ui, "USB", "No device list", th->text_tertiary);
    sui_card_end(ui);
    sui_note(ui, "The kernel finds these devices but has no call that lists them for apps yet. "
                 "A device-list call is proposed for approval; this pane will show them when it lands.");
}

SUI_DEFINE_PANE(settings_pane_devices, "devices", "Devices", build_devices);
