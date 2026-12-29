/*
 * test_proto.c - what the server says and asks of the radio, with a fake radio
 *
 * Part of tcid, a TCI server for radios supported by Hamlib.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "check.h"
#include "map.h"
#include "proto.h"

#define MAX_REQ 32

struct fake
{
    struct radio_info info;
    struct rstate state;
    struct radio_req req[MAX_REQ];
    int n;
    bool full;
    bool sound;                 /* its sound device works */
};

static struct proto p;
static struct fake radio[2];
static char out[4][8192];       /* by client number */
static int64_t now;
static struct audio audio;
static bool with_sound;

static void on_send(void *arg, unsigned client, const char *text)
{
    (void) arg;
    CHECK(client > 0 && client < 4);
    strncat(out[client], text, sizeof(out[0]) - strlen(out[client]) - 1);
}

static bool on_submit(void *ctx, const struct radio_req *req)
{
    struct fake *f = ctx;

    if (f->full && req->kind != REQ_UNKEY)
    {
        return false;
    }

    CHECK(f->n < MAX_REQ);
    f->req[f->n++] = *req;
    return true;
}

static bool is_ready(void *sound)
{
    return ((struct fake *) sound)->sound;
}

static void forget(void)
{
    memset(out, 0, sizeof(out));
    radio[0].n = radio[1].n = 0;
}

static void say(unsigned client, const char *text)
{
    proto_text(&p, client, text, now);
}

static void setup(int n_radios)
{
    int i;
    int k;

    now = 100000;
    proto_init(&p, on_send, NULL);
    audio_init(&audio, NULL, NULL);
    p.audio = with_sound ? &audio : NULL;

    for (i = 0; i < n_radios; i++)
    {
        struct fake *f = &radio[i];
        struct proto_radio pr =
        {
            &f->info, &f->state, on_submit, f, with_sound ? is_ready : NULL, f,
            false
        };

        memset(f, 0, sizeof(*f));
        rstate_init(&f->state);
        snprintf(f->info.name, sizeof(f->info.name), "IC-73%d0", i);
        f->info.min_hz = i ? 1000000 : 30000;
        f->info.max_hz = i ? 450000000 : 74800000;
        f->info.modes = RIG_MODE_USB | RIG_MODE_LSB | RIG_MODE_CW
                        | RIG_MODE_PKTUSB | (i ? RIG_MODE_WFM : 0);
        f->info.can_tx = f->info.can_cw_text = true;
        f->info.channels = 2;
        f->info.can_tune_power = f->sound = true;

        for (k = 0; k < P_COUNT; k++)
        {
            f->info.can_set[k] = f->info.can_get[k] = true;
        }

        /* This radio has no manual notch. */
        f->info.can_set[P_NF] = f->info.can_get[P_NF] = false;

        rstate_set(&f->state, P_FREQ, 14074000 + i, 0);
        rstate_set(&f->state, P_FREQ_B, 7074000, 0);
        rstate_set(&f->state, P_MODE, (int64_t) RIG_MODE_USB, 0);
        rstate_set(&f->state, P_FILTER, 300, 2700);
        rstate_set(&f->state, P_TX_ENABLE, 1, 0);
        rstate_set(&f->state, P_TRX, 0, 0);
        rstate_set(&f->state, P_NB, 0, 0);
        rstate_set(&f->state, P_AF, 50, 0);
        rstate_set(&f->state, P_KEYSPD, 20, 0);
        rstate_set(&f->state, P_DRIVE, 25, 0);
        proto_add_radio(&p, &pr);
    }

    proto_tick(&p, now);
    CHECK(proto_connect(&p, 1, now));
    CHECK(proto_connect(&p, 2, now));
    forget();
}

/* The radio carries out its oldest request. */
static void carry_out(int r, bool ok)
{
    struct fake *f = &radio[r];
    struct radio_req req;
    struct radio_event ev;

    CHECK(f->n > 0);

    if (!f->n)
    {
        return;
    }

    req = f->req[0];
    memmove(&f->req[0], &f->req[1], sizeof(req) * (size_t)(--f->n));

    if (ok && req.kind == REQ_SET)
    {
        rstate_set(&f->state, req.param, req.a, req.b);
    }
    else if (ok && req.kind == REQ_KEY)
    {
        rstate_set(&f->state, P_TRX, 1, 0);
    }
    else if (ok && req.kind == REQ_UNKEY)
    {
        rstate_set(&f->state, P_TRX, 0, 0);
    }

    memset(&ev, 0, sizeof(ev));
    ev.kind = EV_DONE;
    ev.req = req.kind;
    ev.param = req.param;
    ev.client = req.client;
    ev.ok = ok;
    proto_event(&p, r, &ev, now);
}

static void later(int ms)
{
    now += ms;
    proto_tick(&p, now);
}

static bool has(unsigned client, const char *text)
{
    return strstr(out[client], text) != NULL;
}

static void test_greeting(void)
{
    setup(1);
    CHECK(proto_connect(&p, 3, now));
    CHECK(strncmp(out[3], "vfo_limits:30000,74800000;if_limits:0,0;"
                  "trx_count:1;channels_count:2;device:IC-7300;"
                  "receive_only:false;modulations_list:usb,lsb,cw,digu;"
                  "protocol:ExpertSDR3,2.1;", 60) == 0);
    CHECK(has(3, "device:IC-7300;"));
    CHECK(has(3, "modulations_list:usb,lsb,cw,digu;"));
    CHECK(has(3, "vfo:0,0,14074000;dds:0,14074000;vfo:0,1,7074000;"));
    CHECK(has(3, "modulation:0,usb;rx_filter_band:0,300,2700;"));
    CHECK(has(3, "volume:-6;"));
    CHECK(has(3, "trx:0,false;"));
    CHECK(has(3, "tx_frequency:14074000;"));
    /* AetherSDR can tell from what is missing that there is no notch. */
    CHECK(!has(3, "rx_nf_enable"));
    CHECK_STR(out[3] + strlen(out[3]) - 12, "start;ready;");
    CHECK_STR(out[1], "");
}

static void test_new_description(void)
{
    struct radio_event found = { EV_INFO, REQ_SET, P_FREQ, 0, true };

    setup(1);
    proto_event(&p, 0, &found, now);
    CHECK_STR(out[1], "");              /* as before */
    radio[0].info.max_hz = 450000000;
    proto_event(&p, 0, &found, now);
    CHECK(has(1, "vfo_limits:30000,450000000;") && !has(1, "ready"));
    forget();
    proto_event(&p, 0, &found, now);
    CHECK_STR(out[2], "");
}

static void test_set_and_tell(void)
{
    setup(1);
    say(1, "vfo:0,0,14100000;");
    CHECK(radio[0].n == 1 && radio[0].req[0].kind == REQ_SET);
    CHECK(radio[0].req[0].param == P_FREQ && radio[0].req[0].a == 14100000);
    CHECK_STR(out[1], "");      /* not until the radio has done it */
    carry_out(0, true);
    later(30);
    CHECK(has(1, "vfo:0,0,14100000;") && has(2, "vfo:0,0,14100000;"));
    CHECK(has(2, "tx_frequency:14100000;"));

    /* Refused by the radio: only the one who asked hears the real value. */
    forget();
    later(1000);
    say(1, "modulation:0,cw;");
    carry_out(0, false);
    later(30);
    CHECK_STR(out[1], "modulation:0,usb;");
    CHECK_STR(out[2], "");

    /* The queue is full. */
    forget();
    radio[0].full = true;
    say(1, "drive:0,50;");
    CHECK_STR(out[1], "drive:0,25;");
    radio[0].full = false;

    /* The operator turns the dial. */
    forget();
    later(1000);
    rstate_set(&radio[0].state, P_FREQ, 14200000, 0);
    later(30);
    CHECK(has(1, "vfo:0,0,14200000;") && has(2, "vfo:0,0,14200000;"));
    /* No repeats of what hasn't changed. */
    forget();
    later(5000);
    CHECK_STR(out[1], "");
}

static void test_reads(void)
{
    setup(1);
    say(1, "vfo:0,0;");
    CHECK_STR(out[1], "vfo:0,0,14074000;dds:0,14074000;");
    forget();
    say(1, "VFO:0,1;Modulation:0;rx_nb_enable:0;drive:0;");
    CHECK_STR(out[1], "vfo:0,1,7074000;modulation:0,usb;rx_nb_enable:0,false;"
              "drive:0,25;");
    CHECK(radio[0].n == 0);
    forget();

    /* A set with an argument that can't be read is a read (4.7, note 2). */
    say(1, "vfo:0,0,-5;");
    CHECK_STR(out[1], "vfo:0,0,14074000;dds:0,14074000;");
    forget();
    say(1, "vfo:0,0,999999999999;drive:0,101;rx_filter_band:0,300;");
    CHECK(radio[0].n == 0);
    CHECK(has(1, "drive:0,25;") && has(1, "rx_filter_band:0,300,2700;"));
    forget();

    /* Ignored without a reply (4.7, note 5). */
    say(1, "vfo:1,0;vfo:x,0;vfo:0,2;vfo;nonsense:0;nonsense;drive;");
    say(1, "iq_start:0;audio_start:0;spot:K5PTB,CW,7000000,1;keyer:0,1,0;");
    say(1, "agc_gain:0,50;sql_level:0,-80;agc_mode:0,slow;cw_terminal:0,1;");
    say(1, "tune_drive:0,20;hw_sensors_enable:true;cw_macros_delay:20;");
    CHECK_STR(out[1], "");
    CHECK(radio[0].n == 0);
}

static void test_missing_features(void)
{
    setup(1);
    /* A radio without a feature has it off, and says so. */
    say(1, "rx_nf_enable:0,true;rx_nf_enable:0;rx_bin_enable:0,true;");
    CHECK_STR(out[1], "rx_nf_enable:0,false;rx_nf_enable:0,false;"
              "rx_bin_enable:0,false;");
    CHECK(radio[0].n == 0);
    forget();
    say(1, "modulation:0,wfm;");
    CHECK_STR(out[1], "modulation:0,usb;");
    forget();
    say(1, "stop;tune:0,true;if:0,0,500;digu_offset:1500;rx_enable:0,false;"
        "rx_channel_enable:0,1,true;tx_enable:0,false;");
    CHECK_STR(out[1], "start;tune:0,false;if:0,0,0;digu_offset:0;"
              "rx_enable:0,true;rx_channel_enable:0,1,false;"
              "tx_enable:0,true;");
    CHECK(radio[0].n == 0);
    forget();
    /* Once for each receiver in TCI, once in all: the same setting. */
    say(1, "volume:-6;rx_volume:0,0,0;");
    CHECK(radio[0].n == 2 && radio[0].req[0].param == P_AF);
    CHECK(radio[0].req[0].a == 50 && radio[0].req[1].a == 100);
}

static void test_hold(void)
{
    setup(1);
    say(1, "vfo:0,0,14100000;");
    say(2, "vfo:0,0,14200000;");        /* too soon after client 1 */
    CHECK(radio[0].n == 1);
    CHECK_STR(out[2], "vfo:0,0,14074000;dds:0,14074000;");
    say(1, "vfo:0,0,14100010;");        /* client 1 goes on */
    CHECK(radio[0].n == 2);
    say(2, "drive:0,50;");              /* something else is free */
    CHECK(radio[0].n == 3);
    while (radio[0].n)
    {
        carry_out(0, true);
    }

    later(210);
    say(2, "vfo:0,0,14200000;");
    CHECK(radio[0].n == 1);
    carry_out(0, true);

    /* A mode brings its own filter. The client that set the mode, or any
     * other, can change that filter at once. */
    setup(1);
    say(1, "modulation:0,cw;");
    carry_out(0, true);
    rstate_set(&radio[0].state, P_FILTER, -250, 250);
    later(30);
    say(1, "rx_filter_band:0,-100,100;");
    CHECK(radio[0].n == 1 && radio[0].req[0].param == P_FILTER);
    carry_out(0, true);

    /* The operator comes first. */
    later(2000);
    rstate_set(&radio[0].state, P_FREQ, 14300000, 0);
    later(30);
    forget();
    say(1, "vfo:0,0,14100000;");
    CHECK(radio[0].n == 0 && has(1, "14300000"));
    later(210);
    say(1, "vfo:0,0,14100000;");
    CHECK(radio[0].n == 1);
}

static void test_transmit(void)
{
    struct radio_event off = { EV_RADIO_OFF, REQ_UNKEY, P_TRX, 0, true };

    setup(1);
    say(1, "trx:0,true;");
    CHECK(radio[0].n == 1 && radio[0].req[0].kind == REQ_KEY);
    CHECK(proto_tx_client(&p) == 1);
    CHECK_STR(out[1], "");
    say(2, "trx:0,true;");
    CHECK(radio[0].n == 1);
    CHECK_STR(out[2], "trx:0,false;");  /* it isn't on the air yet */
    carry_out(0, true);
    later(30);
    CHECK(has(1, "trx:0,true;") && has(2, "trx:0,true;"));

    /* Again: nothing more is sent to the radio. */
    say(1, "trx:0,true;");
    CHECK(radio[0].n == 0);

    /* Anyone may unkey. */
    forget();
    say(2, "trx:0,false;");
    CHECK(radio[0].n == 1 && radio[0].req[0].kind == REQ_UNKEY);
    carry_out(0, true);
    later(30);
    CHECK(has(1, "trx:0,false;") && has(2, "trx:0,false;"));
    CHECK(proto_tx_client(&p) == 0);

    /* Junk instead of true or false unkeys (it must not leave a carrier). */
    say(1, "trx:0,true;");
    carry_out(0, true);
    say(1, "trx:0,junk;");
    CHECK(radio[0].n == 1 && radio[0].req[0].kind == REQ_UNKEY);

    /* Unkey and key again at once is allowed for the same client. */
    say(1, "trx:0,true;");
    CHECK(radio[0].n == 2 && radio[0].req[1].kind == REQ_KEY);
    say(2, "trx:0,true;");
    CHECK(radio[0].n == 2);
    carry_out(0, true);
    CHECK(proto_tx_client(&p) == 1);
    carry_out(0, true);
    CHECK(p.tx.phase == TX_ON);

    /* The radio times out by itself. */
    rstate_set(&radio[0].state, P_TRX, 0, 0);
    proto_event(&p, 0, &off, now);
    CHECK(proto_tx_client(&p) == 0);

    /* A failed key leaves nothing behind. */
    later(30);
    forget();
    say(1, "trx:0,true;");
    carry_out(0, false);
    CHECK_STR(out[1], "trx:0,false;");
    CHECK(proto_tx_client(&p) == 0);
}

static void test_transmit_refused(void)
{
    setup(1);
    /* No audio over TCI yet: it must not key the microphone instead. */
    say(1, "trx:0,true,tci;");
    say(1, "trx:0,true,TCI;");
    CHECK(radio[0].n == 0);
    CHECK_STR(out[1], "trx:0,false;trx:0,false;");
    say(1, "trx:0,true,mic1;");
    CHECK(radio[0].n == 1);
    carry_out(0, true);
    /* But any form of unkey works. */
    say(1, "trx:0,false,tci;");
    CHECK(radio[0].n == 1 && radio[0].req[0].kind == REQ_UNKEY);
    carry_out(0, true);
    later(30);

    /* The operator is transmitting. */
    rstate_set(&radio[0].state, P_TRX, 1, 0);
    later(30);
    forget();
    say(1, "trx:0,true;");
    CHECK(radio[0].n == 0);
    CHECK_STR(out[1], "trx:0,true;");
    CHECK(proto_tx_client(&p) == 0);
    rstate_set(&radio[0].state, P_TRX, 0, 0);

    /* The radio isn't there. */
    rstate_set(&radio[0].state, P_TX_ENABLE, 0, 0);
    later(30);
    CHECK(has(2, "tx_enable:0,false;"));
    say(1, "trx:0,true;");
    CHECK(radio[0].n == 0);
    say(1, "trx:0,false;");     /* never refused */
    CHECK(radio[0].n == 1);

    /* A receiver. */
    setup(1);
    radio[0].info.can_tx = false;
    say(1, "trx:0,true;cw_macros:0,TEST;");
    CHECK(radio[0].n == 0);
    CHECK_STR(out[1], "trx:0,false;");
}

static void test_client_leaves(void)
{
    /* On the air */
    setup(1);
    say(1, "trx:0,true;");
    carry_out(0, true);
    proto_disconnect(&p, 2);
    CHECK(radio[0].n == 0);
    proto_disconnect(&p, 1);
    CHECK(radio[0].n == 1 && radio[0].req[0].kind == REQ_UNKEY);
    proto_disconnect(&p, 1);
    CHECK(radio[0].n == 1);

    /* Before the radio got to it */
    setup(1);
    say(1, "trx:0,true;");
    proto_disconnect(&p, 1);
    CHECK(radio[0].n == 2 && radio[0].req[1].kind == REQ_UNKEY);

    /* While sending CW */
    setup(1);
    rstate_set(&radio[0].state, P_MODE, (int64_t) RIG_MODE_CW, 0);
    say(1, "cw_macros:0,CQ CQ;");
    carry_out(0, true);
    proto_disconnect(&p, 1);
    CHECK(radio[0].n == 1 && radio[0].req[0].kind == REQ_UNKEY);

    /* A client that has gone is not heard any more. */
    setup(1);
    proto_disconnect(&p, 1);
    say(1, "trx:0,true;");
    CHECK(radio[0].n == 0);
}

static void test_cw(void)
{
    setup(1);
    say(1, "cw_macros:0,TEST;");        /* not in CW */
    CHECK(radio[0].n == 0 && proto_tx_client(&p) == 0);

    rstate_set(&radio[0].state, P_MODE, (int64_t) RIG_MODE_CW, 0);
    later(30);
    forget();
    say(1, "cw_macros:0,PARIS ;");
    CHECK(radio[0].n == 1 && radio[0].req[0].kind == REQ_CW_SEND);
    CHECK_STR(radio[0].req[0].text, "PARIS");
    say(2, "trx:0,true;cw_macros:0,NO;");
    CHECK(radio[0].n == 1);
    carry_out(0, true);
    later(1000);
    CHECK(proto_tx_client(&p) == 1 && !has(1, "cw_macros_empty"));
    later(2000);                        /* PARIS at 20 WPM is under 3 s */
    CHECK(has(1, "cw_macros_empty:0;"));
    CHECK(proto_tx_client(&p) == 0);

    /* Messages replace what is being sent. */
    forget();
    say(1, "cw_macros:0,ONE;");
    carry_out(0, true);
    say(1, "cw_msg:0,TU,K5PTB,5NN;");
    CHECK(radio[0].n == 2 && radio[0].req[0].kind == REQ_CW_STOP);
    CHECK_STR(radio[0].req[1].text, "TU K5PTB 5NN");
    carry_out(0, true);
    CHECK(proto_tx_client(&p) == 1);
    carry_out(0, true);

    /* Stop, by anyone. */
    say(2, "cw_macros_stop;");
    CHECK(radio[0].n == 1 && radio[0].req[0].kind == REQ_CW_STOP);
    carry_out(0, true);
    later(30);
    CHECK(proto_tx_client(&p) == 0 && has(1, "cw_macros_empty:0;"));

    forget();
    say(1, "cw_macros_speed_up:5;");
    CHECK(radio[0].n == 1 && radio[0].req[0].a == 25);
    say(1, "cw_macros_speed_down:7;cw_keyer_speed:99;");
    CHECK(radio[0].n == 2 && radio[0].req[1].a == 13);
    CHECK_STR(out[1], "cw_macros_speed:20;cw_keyer_speed:20;");
}

static void test_sensors(void)
{
    setup(1);
    rstate_set(&radio[0].state, P_SMETER, -80, 0);
    later(1000);
    CHECK_STR(out[1], "");              /* nobody asked */
    say(1, "rx_sensors_enable:true,100;");
    later(30);
    CHECK_STR(out[1], "rx_sensors:0,-80.0;rx_channel_sensors:0,0,-80.0;");
    CHECK_STR(out[2], "");
    forget();
    later(200);
    CHECK_STR(out[1], "");              /* only when it changes */
    rstate_set(&radio[0].state, P_SMETER, -75, 0);
    later(200);
    CHECK(has(1, "rx_sensors:0,-75.0;"));
    forget();
    say(1, "rx_sensors_enable:false;tx_sensors_enable:true;");
    rstate_set(&radio[0].state, P_SMETER, -70, 0);
    rstate_set(&radio[0].state, P_TX_POWER, 475, 0);
    rstate_set(&radio[0].state, P_SWR, 170, 0);
    later(200);
    CHECK_STR(out[1], "");              /* not transmitting */
    rstate_set(&radio[0].state, P_TRX, 1, 0);
    later(200);
    CHECK(has(1, "tx_sensors:0,-100.0,47.5,47.5,1.7;"));
    CHECK(!has(2, "tx_sensors"));
}

static void test_split(void)
{
    setup(1);
    rstate_set(&radio[0].state, P_SPLIT, 1, 0);
    later(30);
    CHECK(has(1, "split_enable:0,true;") && has(1, "tx_frequency:7074000;"));
    say(1, "vfo:0,1,7080000;");
    CHECK(radio[0].n == 1 && radio[0].req[0].param == P_FREQ_B);

    /* A radio with one usable VFO has no channel B. */
    setup(1);
    radio[0].info.channels = 1;
    say(1, "vfo:0,1,7080000;vfo:0,1;");
    CHECK(radio[0].n == 0);
    CHECK_STR(out[1], "");
}

/* The design allows several radios, although only one is accepted so far:
 * nothing here may mix them up. */
static void test_receiver_numbers(void)
{
    setup(2);
    CHECK(proto_connect(&p, 3, now));
    CHECK(has(3, "vfo_limits:30000,450000000;") && has(3, "trx_count:2;"));
    CHECK(has(3, "device:tcid;") && has(3, "wfm"));
    CHECK(has(3, "vfo:0,0,14074000;") && has(3, "vfo:1,0,14074001;"));
    say(1, "vfo:1,0,7000000;");
    CHECK(radio[0].n == 0 && radio[1].n == 1);
    carry_out(1, true);
    say(1, "trx:0,true;");
    carry_out(0, true);
    say(1, "trx:1,true;");
    say(2, "trx:1,true;");
    CHECK(radio[1].n == 0);
    say(1, "trx:1,false;");
    CHECK(proto_tx_client(&p) == 1);    /* that was the other radio */
}

static enum tx_source source(void)
{
    unsigned client;
    int r;

    return proto_tx_source(&p, &client, &r);
}

static void test_audio_commands(void)
{
    /* Without a sound device there is no answer: tcid has no audio. */
    setup(1);
    say(1, "audio_samplerate:12000;audio_start:0;audio_stream_samples;"
        "tune_drive:0,10;tune_drive:0;");
    CHECK_STR(out[1], "");
    proto_connect(&p, 3, now);
    CHECK(!strstr(out[3], "audio_") && !strstr(out[3], "tune_drive"));

    with_sound = true;
    setup(1);
    proto_connect(&p, 3, now);
    CHECK(strstr(out[3], "audio_samplerate:48000;audio_stream_sample_type:"
                 "float32;audio_stream_channels:2;audio_stream_samples:2048;"
                 "tx_stream_audio_buffering:50;"));
    CHECK(strstr(out[3], "tune:0,false;tune_drive:0,10;"));
    forget();
    say(1, "audio_samplerate:12000;audio_samplerate:44100;audio_samplerate;");
    CHECK_STR(out[1], "audio_samplerate:12000;audio_samplerate:12000;"
              "audio_samplerate:12000;");
    CHECK_STR(out[2], "");      /* it is this client's own */
    forget();
    say(1, "audio_stream_sample_type:INT16;audio_stream_channels:7;"
        "audio_stream_samples;audio_stream_samples:1;"
        "tx_stream_audio_buffering:150;");
    CHECK_STR(out[1], "audio_stream_sample_type:int16;audio_stream_channels:2;"
              "audio_stream_samples:512;audio_stream_samples:100;"
              "tx_stream_audio_buffering:150;");
    forget();
    say(1, "audio_start:0;audio_start:5;");
    CHECK(audio_wanted(&audio, 0) && !audio_find(&audio, 2)->rx[0].on);
    CHECK_STR(out[1], "audio_start:0;");        /* there is no receiver 5 */
    CHECK_STR(out[2], "");
    forget();
    say(1, "audio_stop:0;");
    CHECK(!audio_wanted(&audio, 0));
    CHECK_STR(out[1], "audio_stop:0;");
    say(1, "audio_start:0;");
    proto_disconnect(&p, 1);
    CHECK(!audio_wanted(&audio, 0));
}

static void test_transmit_audio(void)
{
    /* Never the microphone instead. */
    with_sound = false;
    setup(1);
    say(1, "trx:0,true,tci;");
    CHECK(radio[0].n == 0);
    CHECK_STR(out[1], "trx:0,false;");

    with_sound = true;
    setup(1);
    radio[0].sound = false;
    say(1, "trx:0,true,tci;");
    CHECK(radio[0].n == 0);
    CHECK_STR(out[1], "trx:0,false;");
    radio[0].sound = true;

    say(1, "trx:0,true,TCI;");
    CHECK(radio[0].n == 1 && radio[0].req[0].kind == REQ_KEY);
    CHECK(radio[0].req[0].a == 1 && radio[0].req[0].b == -1);
    CHECK(proto_busy(&p, 0));
    CHECK(source() == TXS_RADIO);       /* not before the radio is keyed */
    carry_out(0, true);
    CHECK(source() == TXS_CLIENT);
    /* No change of source on the air. */
    say(1, "trx:0,true;");
    CHECK(radio[0].n == 0 && source() == TXS_CLIENT);
    say(2, "trx:0,false;");
    CHECK(source() == TXS_RADIO);       /* silent before the radio unkeys */
    carry_out(0, true);
    CHECK(!proto_busy(&p, 0));

    forget();
    say(1, "trx:0,true,mic1;");
    CHECK(radio[0].req[0].a == 0);
    carry_out(0, true);
    CHECK(source() == TXS_RADIO);
    say(1, "trx:0,false;");
    carry_out(0, true);

    /* The sound device is pulled out on the air. */
    say(1, "trx:0,true,tci;");
    carry_out(0, true);
    radio[0].sound = false;
    forget();
    later(30);
    CHECK(radio[0].n == 1 && radio[0].req[0].kind == REQ_UNKEY);
    CHECK(source() == TXS_RADIO);
    carry_out(0, true);
    /* That doesn't concern the microphone. */
    say(1, "trx:0,true;");
    carry_out(0, true);
    forget();
    later(30);
    CHECK(radio[0].n == 0);
}

static void test_data_modes_only(void)
{
    with_sound = true;
    setup(1);
    p.radio[0].data_only = true;
    say(1, "trx:0,true,tci;tune:0,true;");      /* it is in USB */
    CHECK(radio[0].n == 0);
    CHECK_STR(out[1], "trx:0,false;tune:0,false;");
    say(1, "trx:0,true;");      /* the microphone is what this asks for */
    CHECK(radio[0].n == 1);
    carry_out(0, true);
    later(30);
    CHECK(radio[0].n == 0);
    say(1, "trx:0,false;");
    carry_out(0, true);

    rstate_set(&radio[0].state, P_MODE, (int64_t) RIG_MODE_PKTUSB, 0);
    say(1, "trx:0,true,tci;");
    CHECK(radio[0].n == 1);
    carry_out(0, true);
    later(30);
    CHECK(radio[0].n == 0);
    /* The operator changes to a voice mode on the air. */
    rstate_set(&radio[0].state, P_MODE, (int64_t) RIG_MODE_USB, 0);
    later(30);
    CHECK(radio[0].n == 1 && radio[0].req[0].kind == REQ_UNKEY);
    with_sound = false;
}

static void test_tune(void)
{
    with_sound = false;
    setup(1);
    say(1, "tune:0,true;");
    CHECK(radio[0].n == 0);
    CHECK_STR(out[1], "tune:0,false;");

    with_sound = true;
    setup(1);
    say(1, "tune_drive:0;tune_drive:0,12;tune_drive:0,101;");
    CHECK_STR(out[1], "tune_drive:0,10;tune_drive:0,12;tune_drive:0,12;");
    CHECK_STR(out[2], "tune_drive:0,12;");
    CHECK(radio[0].n == 0);     /* nothing is set until it is used */
    forget();
    say(1, "tune:0,true;");
    CHECK(radio[0].n == 1 && radio[0].req[0].kind == REQ_KEY);
    CHECK(radio[0].req[0].a == 1 && radio[0].req[0].b == 12);
    CHECK_STR(out[1], "");
    carry_out(0, true);
    CHECK(source() == TXS_TONE);
    later(30);
    CHECK(strstr(out[1], "tune:0,true;") && strstr(out[2], "tune:0,true;"));
    forget();
    say(1, "tune:0;tune:0,true;");
    CHECK_STR(out[1], "tune:0,true;tune:0,true;");
    CHECK(radio[0].n == 0);
    say(2, "tune:0,true;trx:0,true;trx:0,true,tci;");
    CHECK(radio[0].n == 0 && source() == TXS_TONE);
    say(1, "tune_drive:0,15;");
    CHECK(radio[0].n == 1 && radio[0].req[0].kind == REQ_TUNE_POWER
          && radio[0].req[0].a == 15);
    forget();
    say(1, "tune:0,junk;");     /* anything but "true" ends it */
    CHECK(radio[0].n == 1 && radio[0].req[0].kind == REQ_UNKEY);
    CHECK(source() == TXS_RADIO);
    later(30);
    CHECK(!has(1, "tune:"));    /* not before the radio has confirmed it */
    carry_out(0, true);
    later(30);
    CHECK(strstr(out[1], "tune:0,false;") && strstr(out[2], "tune:0,false;"));

    /* TRX ends it too, and so does the client's leaving. */
    say(1, "tune:0,true;");
    carry_out(0, true);
    forget();
    say(1, "trx:0,false;");
    CHECK(radio[0].req[0].kind == REQ_UNKEY);
    carry_out(0, true);
    say(1, "tune:0,true;");
    carry_out(0, true);
    forget();
    proto_disconnect(&p, 1);
    CHECK(radio[0].n == 1 && radio[0].req[0].kind == REQ_UNKEY);
    carry_out(0, true);

    /* The radio wouldn't. */
    forget();
    say(2, "tune:0,true;");
    carry_out(0, false);
    CHECK(strstr(out[2], "tune:0,false;"));
    CHECK(p.tx.phase == TX_FREE);

    /* "tune off" isn't an unkey of something else. */
    forget();
    say(2, "trx:0,true;");
    carry_out(0, true);
    forget();
    say(2, "tune:0,false;");
    CHECK(radio[0].n == 0);
    CHECK_STR(out[2], "tune:0,false;");
    say(2, "trx:0,false;");
    carry_out(0, true);

    /* Not in CW: many radios send no audio there. */
    rstate_set(&radio[0].state, P_MODE, (int64_t) RIG_MODE_CW, 0);
    forget();
    say(2, "tune:0,true;");
    CHECK(radio[0].n == 0);
    CHECK_STR(out[2], "tune:0,false;");

    /* A radio whose power can't be put back is tuned with what it has. */
    setup(1);
    radio[0].info.can_tune_power = false;
    say(1, "tune_drive:0,10;tune:0,true;");
    CHECK_STR(out[1], "");
    CHECK(radio[0].n == 1 && radio[0].req[0].b == -1);
    with_sound = false;
}

/* Until a client sets the tune power, it is low. */
static void test_first_tune_power(void)
{
    with_sound = true;
    setup(1);
    CHECK(proto_connect(&p, 3, now));
    CHECK(has(3, "drive:0,25;") && has(3, "tune_drive:0,10;"));
    forget();
    later(30);
    CHECK_STR(out[1], "");

    /* Never above the radio's own power, and everyone hears of it. */
    rstate_set(&radio[0].state, P_DRIVE, 4, 0);
    later(30);
    CHECK(has(1, "tune_drive:0,4;") && has(2, "tune_drive:0,4;"));
    forget();
    say(1, "tune:0,true;");
    CHECK(radio[0].n == 1 && radio[0].req[0].b == 4);
    carry_out(0, true);

    /* The carrier stays as it is until the next one. */
    rstate_set(&radio[0].state, P_DRIVE, 50, 0);
    later(30);
    CHECK(has(1, "drive:0,50;") && !has(1, "tune_drive"));
    say(1, "tune:0,false;");
    carry_out(0, true);
    later(30);
    CHECK(has(1, "tune_drive:0,10;"));
    forget();
    say(1, "tune:0,true;");
    CHECK(radio[0].req[0].b == 10);
    carry_out(0, true);
    say(1, "tune:0,false;");
    carry_out(0, true);

    /* What a client sets counts, and stays. */
    say(1, "tune_drive:0,60;");
    rstate_set(&radio[0].state, P_DRIVE, 5, 0);
    forget();
    later(30);
    CHECK(!has(1, "tune_drive"));
    say(1, "tune:0,true;");
    CHECK(radio[0].req[0].b == 60);

    /* The power isn't known yet. */
    setup(1);
    rstate_forget(&radio[0].state, P_DRIVE);
    p.tune_drive_told[0] = -1;
    say(1, "tune:0,true;");
    CHECK(radio[0].n == 1 && radio[0].req[0].b == 10);
    with_sound = false;
}

static void test_tune_limit(void)
{
    with_sound = true;
    setup(1);
    p.tune_limit_ms = 5000;
    say(1, "tune:0,true;");
    carry_out(0, true);
    later(30);
    forget();
    later(4900);
    CHECK(radio[0].n == 0);
    later(100);
    CHECK(radio[0].n == 1 && radio[0].req[0].kind == REQ_UNKEY);
    later(100);
    CHECK(radio[0].n == 1);     /* asked once: the radio repeats it */
    carry_out(0, true);
    later(30);
    CHECK(has(1, "tune:0,false;") && has(2, "tune:0,false;"));
    CHECK(has(1, "trx:0,false;"));

    /* The next one has all its time, even straight after the last. */
    say(1, "tune:0,true;");
    carry_out(0, true);
    later(30);
    later(4000);
    say(1, "tune:0,false;tune:0,true;");
    carry_out(0, true);
    carry_out(0, true);
    later(30);
    forget();
    later(4000);
    CHECK(radio[0].n == 0);
    later(1000);
    CHECK(radio[0].n == 1 && radio[0].req[0].kind == REQ_UNKEY);
    carry_out(0, true);

    /* Only for a carrier. */
    forget();
    say(1, "trx:0,true,tci;");
    carry_out(0, true);
    later(30);
    later(60000);
    CHECK(radio[0].n == 0);
    with_sound = false;
}

int main(void)
{
    test_greeting();
    test_new_description();
    test_set_and_tell();
    test_reads();
    test_missing_features();
    test_hold();
    test_transmit();
    test_transmit_refused();
    test_client_leaves();
    test_cw();
    test_sensors();
    test_split();
    test_receiver_numbers();
    test_audio_commands();
    test_transmit_audio();
    test_data_modes_only();
    test_tune();
    test_first_tune_power();
    test_tune_limit();
    return DONE();
}
