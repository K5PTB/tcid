# test_spec.py - every command of the TCI 2.1 specification, one test each
#
# usage: test_spec.py TCID [RIGCTLD [SpecTest.test_COMMAND]]
#
# SPEC lists what the specification has, in its order, with the form each
# command may have when tcid sends it. CHECKS says what tcid does with it. A
# command without a check fails the test, and so does anything tcid sends that
# is not in the specification.
#
# tcid drives Hamlib's dummy radio directly. No real radio is used, and the
# sound device is tcid's simulated one.
#
# Part of tcid, a TCI server for radios supported by Hamlib.
# SPDX-License-Identifier: GPL-2.0-or-later

import os
import re
import sys
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import test_server  # noqa: E402

INT = r"-?\d+"
DEC = r"-?\d+\.\d"
BOOL = r"(true|false)"
NONE = ""               # a command without arguments
NEVER = None            # tcid has no reason to send it

# ---- the specification: its sections 4.1 to 4.5 ----

SPEC = {
    # 4.1 Initialization
    "vfo_limits": r"\d+,\d+",
    "if_limits": INT + "," + INT,
    "trx_count": r"\d+",
    "channels_count": r"\d+",
    "device": r"[^,:]+",
    "receive_only": BOOL,
    "modulations_list": r"[a-z]+(,[a-z]+)*",
    "protocol": r"[^,:]+,2\.1",
    "ready": NONE,
    # 4.2 Bidirectional control
    "start": NONE,
    "stop": NEVER,                      # the radio is always started
    "dds": r"0,\d+",
    "if": "0,[01]," + INT,
    "vfo": r"0,[01],\d+",
    "modulation": "0,[a-z]+",
    "trx": "0," + BOOL,
    "tune": "0," + BOOL,
    "drive": r"0,\d+",
    "tune_drive": r"0,\d+",
    "rit_enable": "0," + BOOL,
    "xit_enable": "0," + BOOL,
    "split_enable": "0," + BOOL,
    "rit_offset": "0," + INT,
    "xit_offset": "0," + INT,
    "rx_channel_enable": "0,[01]," + BOOL,
    "rx_filter_band": "0," + INT + "," + INT,
    "cw_macros_speed": r"\d+",
    "cw_macros_delay": NEVER,
    "cw_keyer_speed": r"\d+",
    "volume": INT,
    "mute": BOOL,
    "rx_mute": "0," + BOOL,
    "rx_volume": "0,0," + INT,
    "rx_balance": NEVER,
    "mon_volume": INT,
    "mon_enable": BOOL,
    "agc_mode": "0,(normal|fast|off)",
    "agc_gain": NEVER,
    "rx_nb_enable": "0," + BOOL,
    "rx_nb_param": NEVER,
    "rx_bin_enable": "0," + BOOL,
    "rx_nr_enable": "0," + BOOL,
    "rx_anc_enable": "0," + BOOL,
    "rx_anf_enable": "0," + BOOL,
    "rx_apf_enable": "0," + BOOL,
    "rx_dse_enable": "0," + BOOL,
    "rx_nf_enable": "0," + BOOL,
    "lock": "0," + BOOL,
    "sql_enable": "0," + BOOL,
    "sql_level": NEVER,
    "digl_offset": r"\d+",
    "digu_offset": r"\d+",
    # 4.3 Unidirectional control
    "tx_enable": "0," + BOOL,
    "cw_macros_speed_up": NEVER,
    "cw_macros_speed_down": NEVER,
    "spot": NEVER,
    "spot_delete": NEVER,
    "iq_samplerate": NEVER,
    "audio_samplerate": "(8000|12000|24000|48000)",
    "iq_start": NEVER,
    "iq_stop": NEVER,
    "audio_start": "0",                 # said back: see the README
    "audio_stop": "0",
    "line_out_start": NEVER,
    "line_out_stop": NEVER,
    "line_out_recorder_start": NEVER,
    "line_out_recorder_save": NEVER,
    "line_out_recorder_break": NEVER,
    "spot_clear": NEVER,
    "audio_stream_sample_type": "(int16|int24|int32|float32)",
    "audio_stream_channels": "[12]",
    "audio_stream_samples": r"\d+",
    "tx_stream_audio_buffering": r"\d+",
    # 4.4 Notifications (and some commands)
    "clicked_on_spot": NEVER,
    "rx_clicked_on_spot": NEVER,
    "tx_footswitch": NEVER,
    "tx_frequency": r"\d+",
    "app_focus": NEVER,
    "set_in_focus": NEVER,
    "keyer": NEVER,
    "rx_sensors_enable": NEVER,
    "tx_sensors_enable": NEVER,
    "rx_sensors": "0," + DEC,
    "tx_sensors": ",".join(["0"] + [DEC] * 4),
    "vfo_lock": "0,[01]," + BOOL,
    "rx_channel_sensors": "0,0," + DEC,
    # 4.5 New in 2.1
    "rx_enable": "0," + BOOL,
    "ecoder_switch_rx": NEVER,
    "ecoder_switch_channel": NEVER,
    "hw_sensors_enable": NEVER,
    "cw_macros": NEVER,
    "cw_msg": NEVER,
    "cw_macros_stop": NEVER,
    "cw_terminal": NEVER,
    "hw_sensors": NEVER,
    "cw_mon": NEVER,
    "callsign_send": NEVER,
    "cw_macros_empty": "0",
}

# 4.6 Reserved: a server neither accepts nor sends these.
RESERVED = ("preamp", "preamp_param", "ctcss_enable", "ctcss_mode",
            "ctcss_rx_tone", "ctcss_tx_tone", "ctcss_level", "rx_nf_param",
            "rx_smeter", "tx_power", "tx_swr")


def join(name, *args):
    args = ",".join(a for a in args if a != "")
    return name + (":" + args if args else "")


# ---- the kinds of check ----
#
# Each makes a function of (test, name), where the test has two clients: `a`
# asks, and `b` only listens.

def setting(key, good, bad=(), before=None, also=lambda value: ()):
    """Can be set and read, and every client is told. `good` holds values, or
    pairs (value sent, value told). `bad` ones change nothing and are answered
    with the value there is (4.7, note 2)."""
    def check(t, name):
        if before:
            t.a.ask(before + ";", before)
            t.b.wait(before)
        for value in good:
            sent, told = value if isinstance(value, tuple) else (value, value)
            answer = join(name, key, told)
            start = len(t.b.log)
            t.a.ask(join(name, key, sent) + ";", answer)
            t.b.wait(answer, start=start)
            for other in also(told):
                t.b.wait(other, start=start)
            t.a.ask(join(name, key) + ";", answer)
        t.b.ask(join(name.upper(), key) + ";", answer)
        start = len(t.b.log)
        for value in bad:
            t.a.ask(join(name, key, value) + ";", answer)
        t.b.run(0.3)
        t.assertEqual(t.named(t.b, name, start), [], "after bad values")
        t.b.ask(join(name, key) + ";", answer)
        if key:
            t.bad_receivers(name, key, sent)
    return check


def switch():
    """True is "true" or 1 in any case; all else is false (4.7, note 3)."""
    return setting("0", [("true", "true"), ("false", "false"),
                         ("1", "true"), ("yes", "false"),
                         ("TRUE", "true"), ("0", "false")],
                   before="modulation:0,usb")


def global_switch():
    return setting("", [("true", "true"), ("false", "false"),
                        ("1", "true"), ("yes", "false")])


def fixed(key, value, *attempts):
    """Something no Hamlib radio can change: always the real state."""
    def check(t, name):
        answer = join(name, key, value)
        t.a.ask(join(name, key) + ";", answer)
        start = len(t.b.log)
        for attempt in attempts:
            at = len(t.a.log)
            t.a.ask(join(name, key, attempt) + ";", answer)
            t.assertEqual(t.named(t.a, name, at), [answer])
        t.b.run(0.3)
        t.assertEqual(t.named(t.b, name, start), [])
        if key:
            t.bad_receivers(name, key, attempts[0])
    return check


def per_client(default, good, bad):
    """A setting of the audio stream: each client has its own."""
    def check(t, name):
        t.assertIn(join(name, default), t.a.log)
        for value in good + bad:
            sent, told = value if isinstance(value, tuple) else (value, value)
            t.a.ask(join(name, sent) + ";", join(name, told))
            t.a.ask(name + ";", join(name, told))
        t.b.ask(name + ";", join(name, default))
        t.assertEqual(set(t.named(t.b, name)), {join(name, default)})
    check.audio = True
    return check


def ignored(*forms):
    """There is no real value to answer with, so there is no answer, and
    nothing changes."""
    def check(t, name):
        before = t.description()
        t.nothing(name, *forms)
        t.assertEqual(t.description(), before)
    return check


def told_only(when=None, attempt=""):
    """Only the server sends it: `when` says when. From a client it is
    ignored."""
    def check(t, name):
        if when:
            when(t, name)
        ignored(name, join(name, attempt))(t, name)
    return check


# ---- checks for one command ----

def greeting(pattern):
    def check(t, name):
        for c in (t.a, t.b):
            found = t.named(c, name)
            t.assertEqual(len(found), 1, found)
            t.assertRegex(found[0], "^" + pattern + "$")
    return check


def is_ready(t, name):
    t.assertEqual(t.a.log[-1], "ready")     # the last of the description


def start_stop(t, name):
    """tcid never turns a radio on or off: it is always started."""
    for _ in range(2):
        start = len(t.a.log)
        t.a.ask(name + ";", "start")
        t.assertEqual(t.a.log[start:], ["start"])
    t.a.ask("trx:0;", "trx:0,false")


def dds(t, name):
    setting("0", ["7074000", "14250000"], ["-1", "1", "abc", "99999999999"],
            also=lambda hz: ("vfo:0,0," + hz, "tx_frequency:" + hz))(t, name)


def vfo(t, name):
    bad = ["-1", "1", "abc", "99999999999"]
    setting("0,0", ["7074000", "14250000"], bad,
            also=lambda hz: ("dds:0," + hz,))(t, name)
    setting("0,1", ["7100000", "14255000"], bad)(t, name)
    t.a.ask("vfo:0,0;", "vfo:0,0,14250000")
    # An empty argument is dropped (4.7, note 1), so this reads a channel
    # that doesn't exist.
    ignored("vfo:0,2", "vfo:0,-1", "vfo:0,2,7100000", "vfo:0,,7100000",
            "vfo:0", "vfo:0,x,7100000")(t, name)


def modulation(t, name):
    modes = t.a.last("modulations_list").split(":")[1].split(",")
    t.assertIn("usb", modes)
    good = modes + [(modes[0].upper(), modes[0])]
    setting("0", good, ["bogus", "digu,", "14"])(t, name)


def trx(t, name):
    # Without an argument, or with a microphone named, it is the radio's own.
    for source in ("", "mic1", "mic2", "micpc", "ecoder2"):
        start = len(t.b.log)
        t.a.ask(join("trx", "0", "true", source) + ";", "trx:0,true")
        t.b.wait("trx:0,true", start=start)
        t.b.ask("trx:0;", "trx:0,true")
        start = len(t.b.log)
        t.a.ask("trx:0,false;", "trx:0,false")
        t.b.wait("trx:0,false", start=start)
        t.a.ask("trx:0;", "trx:0,false")
    # Program audio, which this tcid doesn't have: never the microphone.
    start = len(t.b.log)
    t.a.ask("trx:0,true,tci;", "trx:0,false")
    t.b.run(0.5)
    t.assertNotIn("trx:0,true", t.b.log[start:])
    t.bad_receivers(name, "0", "true")
    t.a.ask("trx:0;", "trx:0,false")


def tune(t, name):
    t.a.ask("modulation:0,usb;", "modulation:0,usb")
    t.a.ask("tune:0;", "tune:0,false")
    start = len(t.b.log)
    t.a.ask("tune:0,true;", "tune:0,true")
    t.b.wait("tune:0,true", start=start)
    t.b.wait("trx:0,true", start=start)
    t.b.ask("tune:0;", "tune:0,true")
    t.a.ask("tune:0,false;", "tune:0,false")
    t.b.wait("tune:0,false", start=start)
    t.b.wait("trx:0,false", start=start)
    t.a.ask("modulation:0,cw;", "modulation:0,cw")
    t.a.ask("tune:0,true;", "tune:0,false")     # no tone in CW
    t.bad_receivers(name, "0", "true")
    t.a.ask("trx:0;", "trx:0,false")


def tune_drive(t, name):
    t.a.ask("drive:0,40;", "drive:0,40")
    setting("0", ["10", "0", "100", "25"], ["-1", "101", "abc"])(t, name)
    t.a.ask("drive:0;", "drive:0,40")           # another setting


def rx_filter_band(t, name):
    t.a.ask("modulation:0,usb;", "modulation:0,usb")
    t.b.wait("modulation:0,usb")
    # Hamlib has only a width; the edges come from the mode.
    setting("0", ["300,2700", ("300,2100", "600,2400")],
            ["2700,300", "300", "a,b", "0,99999999"])(t, name)


def rx_channel_enable(t, name):
    fixed("0,0", "true", "false")(t, name)
    fixed("0,1", "false", "true")(t, name)
    ignored("rx_channel_enable:0,2", "rx_channel_enable:0")(t, name)


def intermediate(t, name):
    fixed("0,0", "0", "500", "-500")(t, name)
    fixed("0,1", "0", "500")(t, name)
    ignored("if:0,2", "if:0")(t, name)


def rx_volume(t, name):
    setting("0,0", ["-12", "0", "-60", "-6"], ["1", "-61", "abc"],
            also=lambda db: ("volume:" + db,))(t, name)
    ignored("rx_volume:0,1", "rx_volume:0,1,-6", "rx_volume:0")(t, name)


def agc_mode(t, name):
    setting("0", ["fast", "off", "normal", ("FAST", "fast")])(t, name)
    ignored("agc_mode:0,bogus")(t, name)


def cw_speed(t, name):
    other = {"cw_macros_speed": "cw_keyer_speed",
             "cw_keyer_speed": "cw_macros_speed"}[name]
    setting("", ["28", "5", "60"], ["0", "61", "-5", "abc"],
            also=lambda wpm: (other + ":" + wpm,))(t, name)


def cw_speed_step(sign):
    def check(t, name):
        t.a.ask("cw_macros_speed:28;", "cw_macros_speed:28")
        for step, wpm in ((7, 28 + 7 * sign), (2, 28 + 9 * sign),
                          (60, 60 if sign > 0 else 1)):
            start = len(t.b.log)
            t.a.send("%s:%d;" % (name, step))
            t.b.wait("cw_macros_speed:%d" % wpm, start=start)
            t.b.wait("cw_keyer_speed:%d" % wpm, start=start)
        ignored(name, name + ":0", name + ":-3", name + ":abc")(t, name)
    return check


def audio_start_stop(t, name):
    def sound():
        n = len(t.a.frames)
        t.a.run(0.5)
        return [h.type for _, h, _ in t.a.frames[n:]]

    t.assertEqual(sound(), [])
    t.a.ask("audio_start:0;", "audio_start:0")
    t.assertEqual(set(sound()), {1})
    t.a.ask("audio_stop:0;", "audio_stop:0")
    t.a.run(0.1)
    t.assertEqual(sound(), [])
    t.nothing(name, name + ":9", name + ":x", name)
    t.assertEqual(sound(), [])
    t.b.run(0.1)
    t.assertEqual(t.b.frames, [])
    t.assertEqual(t.named(t.b, name), [])


audio_start_stop.audio = True
tune.audio = True
tune_drive.audio = True


def tx_frequency(t, name):
    """Follows what the radio would transmit on."""
    t.assertEqual(len(t.named(t.b, name)), 1)
    for command, hz in (("vfo:0,0,14074000", 14074000),
                        ("vfo:0,1,14080000", None),
                        ("split_enable:0,true", 14080000),
                        ("split_enable:0,false", 14074000),
                        ("xit_offset:0,300", None),
                        ("xit_enable:0,true", 14074300)):
        start = len(t.b.log)
        t.a.ask(command + ";", command)
        if hz:
            t.b.wait("tx_frequency:%d" % hz, start=start)
        else:
            t.b.run(0.3)
            t.assertEqual(t.named(t.b, name, start), [])


def rx_sensors(t, name):
    """Both kinds, only for the client that asked, and only until it stops."""
    for text in ("rx_sensors_enable:true;", "rx_sensors_enable:true,30;"):
        start = len(t.a.log)
        t.a.send(text)
        t.a.run(1.2)
        for told in ("rx_sensors", "rx_channel_sensors"):
            t.assertTrue(t.named(t.a, told, start), told)
    t.a.send("rx_sensors_enable:false;")
    t.a.run(0.2)
    start = len(t.a.log)
    t.a.run(1.2)
    t.assertEqual(t.named(t.a, "rx_sensors", start), [])
    t.b.run(0.1)
    t.assertEqual(t.named(t.b, "rx_sensors"), [])
    t.nothing("rx_sensors_enable", "rx_sensors_enable")


def tx_sensors(t, name):
    t.a.send("tx_sensors_enable:true,100;")
    t.a.run(0.5)
    t.assertEqual(t.named(t.a, "tx_sensors"), [])   # not transmitting
    t.a.ask("trx:0,true;", "trx:0,true")
    t.a.run(1.5)
    t.assertTrue(t.named(t.a, "tx_sensors"))
    t.a.send("tx_sensors_enable:false;")
    t.a.run(0.2)
    start = len(t.a.log)
    t.a.run(0.5)
    t.assertEqual(t.named(t.a, "tx_sensors", start), [])
    t.a.ask("trx:0,false;", "trx:0,false")
    t.b.run(0.1)
    t.assertEqual(t.named(t.b, "tx_sensors"), [])


def vfo_lock(t, name):
    """The dial lock of a radio holds for both of its VFOs."""
    for state in ("true", "false"):
        start = len(t.b.log)
        t.a.ask("lock:0,%s;" % state, "lock:0," + state)
        for channel in "01":
            t.b.wait("vfo_lock:0,%s,%s" % (channel, state), start=start)
    ignored("vfo_lock:0,0", "vfo_lock:0,0,true")(t, name)


def cw_text(*texts):
    """Everyone hears when it is done. Nothing is sent outside CW."""
    def check(t, name):
        t.a.ask("modulation:0,usb;", "modulation:0,usb")
        for text in texts:
            t.assertEqual(t.a.silent(text + ";", about="cw_macros_empty"), [])
        t.a.ask("modulation:0,cw;", "modulation:0,cw")
        t.a.ask("cw_macros_speed:40;", "cw_macros_speed:40")
        for text in texts:
            start = len(t.b.log)
            t.a.ask(text + ";", "cw_macros_empty:0", timeout=8)
            t.b.wait("cw_macros_empty:0", start=start)
        t.nothing("cw_macros_empty", name, name + ":0", name + ":9,E")
    return check


def cw_msg(t, name):
    cw_text("cw_msg:0,TU,RA6LH,599", "cw_msg:0,_,RA6LH$2,5")(t, name)
    # Correcting a callsign: it is in the radio's keyer by then.
    t.nothing("cw_macros_empty", "cw_msg:RA6LHF")


def cw_macros_stop(t, name):
    t.nothing(name, name)                       # nothing to stop
    t.a.ask("modulation:0,cw;", "modulation:0,cw")
    t.a.ask("cw_macros_speed:10;", "cw_macros_speed:10")
    t.a.send("cw_macros:0,VVV VVV VVV VVV VVV VVV;")
    t.a.run(0.3)
    t.assertEqual(t.named(t.a, "cw_macros_empty"), [])
    start = len(t.b.log)
    t.b.ask(name + ";", "cw_macros_empty:0", timeout=1)     # by anyone
    t.assertEqual(t.named(t.b, name, start), [])


OFFSET = setting("0", ["120", "-300", "0", "500"], ["abc", "9999999"])
DECIBEL = setting("", ["-12", "0", "-60", "-20"], ["1", "-61", "abc"])

CHECKS = {
    "vfo_limits": greeting(r"vfo_limits:\d+,[1-9]\d+"),
    "if_limits": greeting("if_limits:0,0"),
    "trx_count": greeting("trx_count:1"),
    "channels_count": greeting("channels_count:2"),
    "device": greeting("device:Dummy"),
    "receive_only": greeting("receive_only:false"),
    "modulations_list": greeting("modulations_list:.*usb.*"),
    "protocol": greeting("protocol:ExpertSDR3,2.1"),
    "ready": is_ready,
    "start": start_stop,
    "stop": start_stop,
    "dds": dds,
    "if": intermediate,
    "vfo": vfo,
    "modulation": modulation,
    "trx": trx,
    "tune": tune,
    "drive": setting("0", ["40", "0", "100", "75"], ["-1", "101", "abc"]),
    "tune_drive": tune_drive,
    "rit_enable": switch(),
    "xit_enable": switch(),
    "split_enable": switch(),
    "rit_offset": OFFSET,
    "xit_offset": OFFSET,
    "rx_channel_enable": rx_channel_enable,
    "rx_filter_band": rx_filter_band,
    "cw_macros_speed": cw_speed,
    # The radio's keyer has a delay of its own, which Hamlib can't tell.
    "cw_macros_delay": ignored("cw_macros_delay", "cw_macros_delay:100"),
    "cw_keyer_speed": cw_speed,
    "volume": DECIBEL,
    "mute": global_switch(),
    "rx_mute": switch(),
    "rx_volume": rx_volume,
    "rx_balance": ignored("rx_balance:0,0", "rx_balance:0,0,12"),
    "mon_volume": DECIBEL,
    "mon_enable": global_switch(),
    "agc_mode": agc_mode,
    # Hamlib's levels for these have no unit that TCI could use.
    "agc_gain": ignored("agc_gain:0", "agc_gain:0,87"),
    "rx_nb_enable": switch(),
    "rx_nb_param": ignored("rx_nb_param:0", "rx_nb_param:0,70,25"),
    "rx_bin_enable": fixed("0", "false", "true"),
    "rx_nr_enable": switch(),
    "rx_anc_enable": fixed("0", "false", "true"),
    "rx_anf_enable": switch(),
    "rx_apf_enable": switch(),
    "rx_dse_enable": fixed("0", "false", "true"),
    "rx_nf_enable": switch(),
    "lock": switch(),
    "sql_enable": switch(),
    "sql_level": ignored("sql_level:0", "sql_level:0,-83"),
    "digl_offset": fixed("", "0", "1500"),
    "digu_offset": fixed("", "0", "2200"),
    "tx_enable": fixed("0", "true", "false"),
    "cw_macros_speed_up": cw_speed_step(1),
    "cw_macros_speed_down": cw_speed_step(-1),
    "spot": ignored("spot:RN6LHF,CW,7100000,16711680,ANY_TEXT"),
    "spot_delete": ignored("spot_delete:RN6LHF"),
    "iq_samplerate": ignored("iq_samplerate", "iq_samplerate:48000"),
    "audio_samplerate": per_client("48000", ["8000", "12000", "24000"],
                                   [("44100", "24000"), ("abc", "24000")]),
    "iq_start": ignored("iq_start:0"),
    "iq_stop": ignored("iq_stop:0"),
    "audio_start": audio_start_stop,
    "audio_stop": audio_start_stop,
    "line_out_start": ignored("line_out_start:0"),
    "line_out_stop": ignored("line_out_stop:0"),
    "line_out_recorder_start": ignored("line_out_recorder_start:0,250"),
    "line_out_recorder_save": ignored("line_out_recorder_save:0,D|\\a.mp3"),
    "line_out_recorder_break": ignored("line_out_recorder_break:0"),
    "spot_clear": ignored("spot_clear"),
    "audio_stream_sample_type": per_client(
        "float32", ["int16", "int24", "int32", ("FLOAT32", "float32"),
                    ("Int16", "int16")], [("int8", "int16")]),
    "audio_stream_channels": per_client(
        "2", ["1", "2"], [("0", "1"), ("5", "2"), ("abc", "2")]),
    "audio_stream_samples": per_client(
        "2048", ["200", "512"], [("50", "100"), ("9999", "2048"),
                                 ("abc", "2048")]),
    "tx_stream_audio_buffering": per_client(
        "50", ["150"], [("10", "50"), ("9999", "500"), ("abc", "500")]),
    # No panorama, footswitch or window of ExpertSDR3 here.
    "clicked_on_spot": told_only(attempt="RN6LHF,7147500"),
    "rx_clicked_on_spot": told_only(attempt="0,1,RN6LHF,7147500"),
    "tx_footswitch": told_only(attempt="0,true"),
    "tx_frequency": told_only(tx_frequency, "7140000"),
    "app_focus": told_only(attempt="true"),
    "set_in_focus": ignored("set_in_focus"),
    # Hamlib has no way to key a radio element by element in time.
    "keyer": ignored("keyer:0,true,0;keyer:0,false,60"),
    "rx_sensors_enable": rx_sensors,
    "tx_sensors_enable": tx_sensors,
    "rx_sensors": told_only(rx_sensors, "0,-71.5"),
    "tx_sensors": told_only(tx_sensors, "0,-27.2,47.4,67.5,1.7"),
    "vfo_lock": vfo_lock,
    "rx_channel_sensors": told_only(rx_sensors, "0,0,-71.5"),
    "rx_enable": fixed("0", "true", "false"),
    "ecoder_switch_rx": ignored("ecoder_switch_rx:0", "ecoder_switch_rx:0,1"),
    "ecoder_switch_channel": ignored("ecoder_switch_channel:0",
                                     "ecoder_switch_channel:0,1"),
    "hw_sensors_enable": ignored("hw_sensors_enable:true,500"),
    "cw_macros": cw_text("cw_macros:0,E", "cw_macros:0,TU RA6LH 599"),
    "cw_msg": cw_msg,
    "cw_macros_stop": cw_macros_stop,
    "cw_terminal": ignored("cw_terminal:0,true", "cw_terminal:0,false"),
    # Hamlib doesn't say what the radio's keyer has sent so far.
    "hw_sensors": told_only(attempt="13.8,4.5,42.0"),
    "cw_mon": told_only(attempt="T"),
    "callsign_send": told_only(attempt="ra6lh"),
    "cw_macros_empty": told_only(cw_text("cw_macros:0,E"), "0"),
}


class SpecTest(unittest.TestCase):
    """One test for each command: they are added below."""

    def begin(self, audio=False):
        self.tcid = test_server.Tcid("-m", "1", *(
            ["--audio", "dummy"] if audio else []))
        self.addCleanup(self.tcid.stop)
        self.clients = []
        self.a = self.client()
        self.b = self.client()

    def client(self):
        self.clients.append(self.tcid.client())
        return self.clients[-1]

    @staticmethod
    def named(c, name, start=0):
        return [x for x in c.log[start:] if x.split(":")[0] == name]

    def description(self):
        """What a new client is told: all the settings there are."""
        c = self.client()
        c.drop()
        return list(c.log)

    def nothing(self, name, *forms):
        """No answer to any of these, and tcid still listens."""
        self.a.run(0.1)
        start = len(self.a.log)
        for form in forms:
            self.a.send(form + ";")
        self.a.run(0.5)
        self.assertEqual(self.named(self.a, name, start), [], forms)
        self.a.ask("digl_offset;", "digl_offset:0")

    def bad_receivers(self, name, key, value):
        rest = key.split(",")[1:]
        forms = [name]
        for receiver in ("1", "9", "-1", "x"):
            forms += [join(name, receiver, *rest),
                      join(name, receiver, *rest, value)]
        ignored(*forms)(self, name)

    def check_all_sent(self):
        """Nothing tcid said may be outside the specification."""
        for c in self.clients:
            for line in c.log:
                name, colon, args = line.partition(":")
                self.assertIsNotNone(SPEC.get(name), line)
                self.assertRegex(args, "^(%s)$" % SPEC[name], line)
                self.assertEqual(bool(colon), SPEC[name] != NONE, line)

    def test__table_is_complete(self):
        self.assertEqual(set(CHECKS), set(SPEC))
        self.assertEqual(len(SPEC), 98)

    def test__reserved_and_unknown(self):
        self.begin()
        before = self.description()
        start = len(self.a.log)
        for name in RESERVED + ("nonsense",):
            self.a.send("%s;%s:0;%s:0,true;" % ((name,) * 3))
        self.a.run(0.5)
        self.assertEqual(self.a.log[start:], [])
        self.assertEqual(self.description(), before)


def add_test(name, check):
    def test(self):
        self.begin(getattr(check, "audio", False))
        check(self, name)
        for c in self.clients[:2]:
            c.run(0.1)
        self.check_all_sent()
    setattr(SpecTest, "test_" + name, test)


for command in SPEC:
    if command in CHECKS:
        add_test(command, CHECKS[command])

if __name__ == "__main__":
    test_server.main()
