/*
 * test_text.c - parsing, conversions, CW text, settings, web page origins
 *
 * Part of tcid, a TCI server for radios supported by Hamlib.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdlib.h>

#include "check.h"
#include "config.h"
#include "cw.h"
#include "map.h"
#include "server.h"
#include "tci.h"

static void test_parse(void)
{
    const char *p = "VFO:0,1,7100000; start ;\n Modulation:0, usb ;vfo:0";
    struct tci_cmd c;
    int64_t n;
    char big[2 * TCI_MAX_CMD];

    CHECK(tci_next(&p, &c) == TCI_OK);
    CHECK_STR(c.name, "vfo");
    CHECK(c.argc == 3 && tci_arg_int(&c, 2, &n) && n == 7100000);
    CHECK(!tci_arg_int(&c, 3, &n));
    CHECK(tci_next(&p, &c) == TCI_OK);
    CHECK_STR(c.name, "start");
    CHECK(c.argc == 0);
    CHECK(tci_next(&p, &c) == TCI_OK);
    CHECK_STR(c.name, "modulation");
    CHECK_STR(c.argv[1], "usb");
    CHECK(tci_next(&p, &c) == TCI_END);

    /* 4.7 note 1: VFO:0,,7100000 is VFO:0,7100000 */
    p = "VFO:0,,7100000;;:1;trx:0,TRUE;trx:0,yes;trx:0,1;";
    CHECK(tci_next(&p, &c) == TCI_OK && c.argc == 2);
    CHECK(tci_arg_int(&c, 1, &n) && n == 7100000);
    CHECK(tci_next(&p, &c) == TCI_BAD);
    CHECK(tci_next(&p, &c) == TCI_BAD);
    CHECK(tci_next(&p, &c) == TCI_OK && tci_arg_bool(&c, 1));
    CHECK(tci_next(&p, &c) == TCI_OK && !tci_arg_bool(&c, 1));
    CHECK(tci_next(&p, &c) == TCI_OK && tci_arg_bool(&c, 1));
    CHECK(!tci_arg_bool(&c, 2));

    p = "a:nan;a:1e99;a:12x;a:-5;a:14074000.0;";
    CHECK(tci_next(&p, &c) == TCI_OK && !tci_arg_int(&c, 0, &n));
    CHECK(tci_next(&p, &c) == TCI_OK && !tci_arg_int(&c, 0, &n));
    CHECK(tci_next(&p, &c) == TCI_OK && !tci_arg_int(&c, 0, &n));
    CHECK(tci_next(&p, &c) == TCI_OK && tci_arg_int(&c, 0, &n) && n == -5);
    CHECK(tci_next(&p, &c) == TCI_OK && tci_arg_int(&c, 0, &n)
          && n == 14074000);

    /* Too long, and too many arguments: skipped, and the next one is fine. */
    memset(big, 'x', sizeof(big));
    strcpy(big + sizeof(big) - 8, ";ready;");
    p = big;
    CHECK(tci_next(&p, &c) == TCI_BAD);
    CHECK(tci_next(&p, &c) == TCI_OK);
    CHECK_STR(c.name, "ready");
    p = "a:1,2,3,4,5,6,7,8,9;b;";
    CHECK(tci_next(&p, &c) == TCI_BAD);
    CHECK(tci_next(&p, &c) == TCI_OK);
    CHECK_STR(c.name, "b");
}

static void test_clean(void)
{
    char out[8];

    tci_clean(out, sizeof(out), "IC:7,3;00\n");
    CHECK_STR(out, "IC7300");
    tci_clean(out, sizeof(out), "0123456789");
    CHECK_STR(out, "0123456");
    tci_clean(out, sizeof(out), NULL);
    CHECK_STR(out, "");
}

static void test_modes(void)
{
    rmode_t ic7300 = RIG_MODE_AM | RIG_MODE_CW | RIG_MODE_USB | RIG_MODE_LSB
                     | RIG_MODE_RTTY | RIG_MODE_FM | RIG_MODE_CWR
                     | RIG_MODE_RTTYR | RIG_MODE_PKTLSB | RIG_MODE_PKTUSB;
    char s[256];

    map_mode_name(RIG_MODE_PKTUSB, s, sizeof(s));
    CHECK_STR(s, "digu");
    map_mode_name(RIG_MODE_CWR, s, sizeof(s));
    CHECK_STR(s, "cwr");
    map_mode_name(RIG_MODE_RTTYR, s, sizeof(s));
    CHECK_STR(s, "rttyr");
    map_mode_name(RIG_MODE_NONE, s, sizeof(s));
    CHECK_STR(s, "");

    map_mode_list(ic7300, s, sizeof(s));
    CHECK_STR(s, "usb,lsb,cw,cwr,am,fm,digu,digl,rtty,rttyr");
    map_mode_list(RIG_MODE_SAM | RIG_MODE_AMS, s, sizeof(s));
    CHECK_STR(s, "sam");

    CHECK(map_mode_find("DIGU", ic7300) == RIG_MODE_PKTUSB);
    CHECK(map_mode_find("digu", RIG_MODE_USB) == RIG_MODE_NONE);
    CHECK(map_mode_find("nfm", ic7300) == RIG_MODE_FM);
    CHECK(map_mode_find("nfm", RIG_MODE_FM | RIG_MODE_FMN) == RIG_MODE_FMN);
    CHECK(map_mode_find("rttyr", ic7300) == RIG_MODE_RTTYR);
    CHECK(map_mode_find("sam", RIG_MODE_AMS) == RIG_MODE_AMS);
    CHECK(map_mode_find("nonsense", ic7300) == RIG_MODE_NONE);
    CHECK(map_mode_is_cw(RIG_MODE_CWR) && !map_mode_is_cw(RIG_MODE_USB));
}

static void test_filter(void)
{
    int low;
    int high;

    map_filter_edges(RIG_MODE_USB, 2400, &low, &high);
    CHECK(low == 300 && high == 2700);
    map_filter_edges(RIG_MODE_PKTLSB, 2400, &low, &high);
    CHECK(low == -2700 && high == -300);
    map_filter_edges(RIG_MODE_CW, 500, &low, &high);
    CHECK(low == -250 && high == 250);
    map_filter_edges(RIG_MODE_RTTY, 500, &low, &high);
    CHECK(low == -650 && high == -150);
    map_filter_edges(RIG_MODE_AM, 6000, &low, &high);
    CHECK(low == -3000 && high == 3000);
}

static void test_levels(void)
{
    enum agc_level_e few[] = { RIG_AGC_FAST, RIG_AGC_SLOW };
    int percent;
    int n;

    CHECK(map_db_from_percent(100) == 0);
    CHECK(map_db_from_percent(50) == -6);
    CHECK(map_db_from_percent(0) == -60);
    CHECK(map_percent_from_db(-60) == 0);
    CHECK(map_percent_from_db(-59) == 1);
    CHECK(map_percent_from_db(5) == 100);

    /* What is reported and set again must not creep. */
    for (percent = 0; percent <= 100; percent++)
    {
        int db = map_db_from_percent(percent);

        if (db > -30)
        {
            CHECK(map_db_from_percent(map_percent_from_db(db)) == db);
        }
    }

    CHECK(map_dbm_from_s9(0, 14074000) == -73);
    CHECK(map_dbm_from_s9(20, 14074000) == -53);
    CHECK(map_dbm_from_s9(0, 144174000) == -93);

    CHECK(map_agc_find("FAST", &n) && n == AGC_FAST);
    CHECK(!map_agc_find("slow", &n));
    CHECK(map_agc_from_hamlib(RIG_AGC_OFF) == AGC_OFF);
    CHECK(map_agc_from_hamlib(RIG_AGC_SUPERFAST) == AGC_FAST);
    CHECK(map_agc_from_hamlib(RIG_AGC_SLOW) == AGC_NORMAL);
    CHECK(map_agc_to_hamlib(AGC_NORMAL, NULL, 0, &n) && n == RIG_AGC_MEDIUM);
    CHECK(map_agc_to_hamlib(AGC_NORMAL, few, 2, &n) && n == RIG_AGC_SLOW);
    CHECK(!map_agc_to_hamlib(AGC_OFF, few, 2, &n));
}

static void parse_one(struct tci_cmd *c, const char *text)
{
    CHECK(tci_next(&text, c) == TCI_OK);
}

static void test_cw(void)
{
    struct tci_cmd c;
    char s[128];

    /* The examples in 3.2.1 and 3.2.2 */
    cw_macro_text(s, sizeof(s), ">TU <RA6LH >>599 004 |SK|");
    CHECK_STR(s, "TU RA6LH 599 004 SK");
    cw_macro_text(s, sizeof(s), "A^B~C*D");
    CHECK_STR(s, "A:B,C;D");
    parse_one(&c, "cw_msg:0,TU,RA6LH,599 004;");
    cw_msg_text(s, sizeof(s), &c);
    CHECK_STR(s, "TU RA6LH 599 004");
    parse_one(&c, "cw_msg:0,TU,RA6LH$2,599 004;");
    cw_msg_text(s, sizeof(s), &c);
    CHECK_STR(s, "TU RA6LH RA6LH 599 004");
    parse_one(&c, "cw_msg:0,_,RA6$2,599 004;");
    cw_msg_text(s, sizeof(s), &c);
    CHECK_STR(s, "RA6 RA6 599 004");
    parse_one(&c, "cw_msg:RA6LH;");
    cw_msg_text(s, sizeof(s), &c);
    CHECK_STR(s, "");

    /* PARIS and a space is 50 dots: 1 minute at 1 WPM. */
    CHECK(cw_duration_ms("PARIS ", 1) == 60000);
    CHECK(cw_duration_ms("PARIS ", 20) == 3000);
    CHECK(cw_duration_ms("", 20) == 0);
}

static bool read_text(struct config *c, const char *text, char *err,
                      size_t errlen)
{
    static const char name[] = "tcid-test-text.conf";   /* where it runs */
    FILE *f = fopen(name, "w");
    bool ok;

    CHECK(f != NULL);

    if (!f)
    {
        return false;
    }

    CHECK(fputs(text, f) >= 0);
    CHECK(fclose(f) == 0);
    config_defaults(c);
    err[0] = '\0';
    ok = config_read(c, name, err, errlen);
    remove(name);
    return ok;
}

static void test_config(void)
{
    static struct config c;
    char err[512] = "";

    config_defaults(&c);
    CHECK(c.port == 50002 && c.tune_limit_s == 30);
    CHECK_STR(c.listen, "local");
    CHECK(!config_check(&c, err, sizeof(err)));

    err[0] = '\0';
    CHECK(read_text(&c, "# a comment\n[tcid]\nlisten = 100.64.0.7\n"
                    "port=50005\nlink_timeout = 5\ntune_limit = 60\n\n[radio]\nmodel = 3073\n"
                    "device = /dev/cu.SLAB\nspeed = 19200\n"
                    "hamlib = civaddr=0x94\nhamlib = ptt_type=RTS\n", err,
                    sizeof(err)));
    CHECK_STR(err, "");
    CHECK_STR(c.listen, "100.64.0.7");
    CHECK(c.port == 50005 && c.link_timeout_s == 5 && c.n_radios == 1);
    CHECK(c.tune_limit_s == 60);
    CHECK(c.radio[0].model == 3073 && c.radio[0].speed == 19200);
    CHECK(c.radio[0].poll_ms == 200 && c.radio[0].n_conf == 2);
    CHECK_STR(c.radio[0].device, "/dev/cu.SLAB");
    CHECK_STR(c.radio[0].conf[1], "ptt_type=RTS");
    CHECK(config_check(&c, err, sizeof(err)));

    /* Two radios are read, but not accepted yet. */
    CHECK(read_text(&c, "[radio]\nmodel=1\n[radio]\nmodel=6\n", err,
                    sizeof(err)));
    CHECK(c.n_radios == 2 && !config_check(&c, err, sizeof(err)));
    CHECK(strstr(err, "one radio") != NULL);

    CHECK(!read_text(&c, "[tcid]\nport = 99999\n", err, sizeof(err)));
    CHECK(strstr(err, "line 2") != NULL);
    CHECK(!read_text(&c, "[tcid]\nmodle = 1\n", err, sizeof(err)));
    CHECK(!read_text(&c, "[radio]\nport = 1\n", err, sizeof(err)));
    CHECK(!read_text(&c, "[radio]\nhamlib = civaddr\n", err, sizeof(err)));
    CHECK(!read_text(&c, "[rig]\n", err, sizeof(err)));
    CHECK(!read_text(&c, "port\n", err, sizeof(err)));
    CHECK(!config_read(&c, "/nonexistent/tcid.conf", err, sizeof(err)));
}

static void test_origin(void)
{
    /* Programs */
    CHECK(origin_allowed(NULL, "127.0.0.1:50002", ""));
    CHECK(origin_allowed("", "127.0.0.1:50002", ""));
    CHECK(origin_allowed("http://127.0.0.1:50002", "127.0.0.1:50002", ""));
    CHECK(origin_allowed("http://localhost:50002", "localhost:50002", ""));
    CHECK(origin_allowed("http://[fd7a::1]:50002", "[fd7a::1]:50002", ""));
    /* Pages from elsewhere */
    CHECK(!origin_allowed("https://example.com", "127.0.0.1:50002", ""));
    CHECK(!origin_allowed("null", "127.0.0.1:50002", ""));
    CHECK(!origin_allowed("null", "null", ""));
    CHECK(!origin_allowed("http://192.168.1.9", "192.168.1.5:50002", ""));
    CHECK(!origin_allowed("http://127.0.0.1.example.com",
                          "127.0.0.1:50002", ""));
    /* A name its owner has pointed at this computer */
    CHECK(!origin_allowed("http://evil.example:50002", "evil.example:50002",
                          ""));
    CHECK(!origin_allowed("http://abc:50002", "abc:50002", ""));
    /* Asked for */
    CHECK(origin_allowed("https://shack.example", "10.0.0.1:50002",
                         "other.example, shack.example"));
    CHECK(!origin_allowed("https://ck.example", "10.0.0.1:50002",
                          "shack.example"));
    CHECK(origin_allowed("null", "10.0.0.1:50002", "*"));
}

int main(void)
{
    test_parse();
    test_clean();
    test_modes();
    test_filter();
    test_levels();
    test_cw();
    test_config();
    test_origin();
    return DONE();
}
