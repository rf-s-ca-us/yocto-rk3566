/*
 * Host unit tests and visual PPM snapshot generator for meetup-display.
 */

#define MEETUP_NO_MAIN
#include "meetup-display.c"

#include <assert.h>

static void write_temp_file(const char *path, const char *content) {
    FILE *fp = fopen(path, "w");
    assert(fp != NULL);
    fputs(content, fp);
    fclose(fp);
}

static void test_json_and_cmdline_parsers(void) {
    char out[128];
    long long val = -1;

    const char *tricky =
        "{\n"
        "  \"message\": \"fake \\\"state\\\": \\\"failed\\\" text\",\n"
        "  \"state\": \"upgrading\",\n"
        "  \"percent\": 64,\n"
        "  \"step\": 2,\n"
        "  \"target_slot\": \"B\",\n"
        "  \"ts\": 1797000000\n"
        "}\n";
    assert(json_get_flat_string(tricky, "state", out, sizeof(out)));
    assert(strcmp(out, "upgrading") == 0);
    assert(json_get_flat_string(tricky, "target_slot", out, sizeof(out)));
    assert(strcmp(out, "B") == 0);
    assert(json_get_flat_long(tricky, "percent", &val) && val == 64);
    assert(json_get_flat_long(tricky, "step", &val) && val == 2);
    assert(json_get_flat_long(tricky, "ts", &val) && val == 1797000000LL);

    char slot[8] = "";
    assert(parse_slot_from_cmdline_text("root=PARTUUID=614e0000-0000 rauc.slot=A console=ttyFIQ0", slot, sizeof(slot)));
    assert(strcmp(slot, "A") == 0);
    assert(parse_slot_from_cmdline_text("myrauc.slot=A rauc.slot=b\n", slot, sizeof(slot)));
    assert(strcmp(slot, "B") == 0);
    assert(!parse_slot_from_cmdline_text("myrauc.slot=A rauc.slot=C", slot, sizeof(slot)));

    assert(is_non_loopback_rem_addr("593799A1:0016", false));
    assert(!is_non_loopback_rem_addr("0100007F:0016", false));
    assert(!is_non_loopback_rem_addr("00000000:0000", false));
    assert(!is_non_loopback_rem_addr("0000000000000000FFFF00000100007F:A838", true));
    assert(!is_non_loopback_rem_addr("00000000000000000000000001000000:0016", true));
    assert(is_non_loopback_rem_addr("20010DB8000000000000000000000001:0016", true));
}

static void test_ota_state_timeout(void) {
    const char *tmp = "/tmp/test-meetup-state.json";
    write_temp_file(tmp, "{\"state\":\"failed\",\"err1\":\"bad sig\",\"ts\":1000}\n");

    MeetupOtaState st;
    load_ota_state(tmp, &st, 1005);
    assert(strcmp(st.state, "failed") == 0);

    load_ota_state(tmp, &st, 1020);
    assert(strcmp(st.state, "idle") == 0);
    remove(tmp);
}

static void render_visual_snapshots(void) {
    uint32_t *canvas = malloc((size_t)SCREEN_W * SCREEN_H * sizeof(uint32_t));
    assert(canvas != NULL);

    MeetupUiConfig cfg;
    MeetupSysInfo sys;
    MeetupOtaState ota;

    /* 1. Standby (Slot A, v1.0, Tunnel Online) */
    snprintf(cfg.version, sizeof(cfg.version), "v1.0");
    snprintf(cfg.theme, sizeof(cfg.theme), "standby");
    snprintf(cfg.subtitle, sizeof(cfg.subtitle), "RK3566 REMOTE READY");
    cfg.tz_offset_hours = 8;
    snprintf(sys.slot, sizeof(sys.slot), "A");
    sys.tunnel_online = true;
    sys.temp_c = 54.2;
    sys.uptime_s = 3725;
    snprintf(sys.time_str, sizeof(sys.time_str), "22:15:08");
    reset_ota_state(&ota);
    render_frame(canvas, &cfg, &sys, &ota, 0);
    assert(write_ppm("/tmp/meetup-preview-standby.ppm", canvas));

    /* 2. Upgrading (64%, step 2, SLOT B) */
    snprintf(ota.state, sizeof(ota.state), "upgrading");
    ota.percent = 64;
    ota.step = 2;
    snprintf(ota.target_slot, sizeof(ota.target_slot), "B");
    snprintf(ota.message, sizeof(ota.message), "43%% Copying image to rootfs.1 (1.42 GB / 2.20 GB)");
    render_frame(canvas, &cfg, &sys, &ota, 64);
    assert(write_ppm("/tmp/meetup-preview-upgrading.ppm", canvas));

    /* 3. Failed (with 2 critical error lines & tunnel offline) */
    sys.tunnel_online = false;
    snprintf(ota.state, sizeof(ota.state), "failed");
    snprintf(ota.err1, sizeof(ota.err1), "Signature verification failed: Invalid signature");
    snprintf(ota.err2, sizeof(ota.err2), "Installing /var/lib/containers/ota/bad.raucb failed");
    render_frame(canvas, &cfg, &sys, &ota, 0);
    assert(write_ppm("/tmp/meetup-preview-failed.ppm", canvas));

    /* 4. Verified (Slot B, v1.1, Tunnel Online) */
    sys.tunnel_online = true;
    snprintf(cfg.version, sizeof(cfg.version), "v1.1");
    snprintf(cfg.theme, sizeof(cfg.theme), "verified");
    snprintf(cfg.subtitle, sizeof(cfg.subtitle), "OTA VERIFIED · HELLO SHENZHEN");
    snprintf(sys.slot, sizeof(sys.slot), "B");
    reset_ota_state(&ota);
    render_frame(canvas, &cfg, &sys, &ota, 0);
    assert(write_ppm("/tmp/meetup-preview-verified.ppm", canvas));

    free(canvas);
}

static void assert_all_glyphs_present(const MeetupFont *font, const char *text) {
    const char *p = text;
    while (*p) {
        uint32_t cp = utf8_next(&p);
        assert(find_glyph(font, cp) != NULL);
    }
}

static void test_fonts_cover_ui_strings(void) {
    assert_all_glyphs_present(&FONT_MD, "校验固件签名");
    assert_all_glyphs_present(&FONT_MD, "写入目标分区");
    assert_all_glyphs_present(&FONT_MD, "切换启动槽位");
    assert_all_glyphs_present(&FONT_MD, "准备重启上线");
    assert_all_glyphs_present(&FONT_MD, "5 秒后自动返回待机画面...");
    assert_all_glyphs_present(&FONT_SM, "5 秒后自动返回待机画面...");
    assert_all_glyphs_present(&FONT_MD, "CPU 54.2°C  ·  UP 01:02:05");
}

static void test_proc_net_tunnel_matching(void) {
    const char *tmp = "/tmp/test-meetup-tcp";
    write_temp_file(tmp,
        "  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode\n"
        "   7: 7100A8C0:9C98 593799A1:0016 01 00000000:00000000 01:00000026 00000000     0        0 39650 3\n"
        "  11: 0100007F:A838 0100007F:0016 01 00000000:00000000 00:00000000 00000000     0        0 40660 1\n"
        "  12: 7100A8C0:9C99 593799A1:0016 02 00000000:00000000 00:00000000 00000000     0        0 49999 1\n");

    uint64_t only_loopback[] = {40660};
    assert(!proc_net_has_established_inode(tmp, false, only_loopback, 1));

    uint64_t only_syn_sent[] = {49999};
    assert(!proc_net_has_established_inode(tmp, false, only_syn_sent, 1));

    uint64_t vps_estab[] = {40660, 39650};
    assert(proc_net_has_established_inode(tmp, false, vps_estab, 2));
    remove(tmp);
}

int main(void) {
    test_json_and_cmdline_parsers();
    test_ota_state_timeout();
    test_fonts_cover_ui_strings();
    test_proc_net_tunnel_matching();
    render_visual_snapshots();
    printf("test-meetup-display: all unit tests & 4 PPM snapshots passed\n");
    return 0;
}
