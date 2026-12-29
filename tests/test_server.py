# test_server.py - tcid as a whole, against Hamlib's simulated radios
#
# usage: test_server.py TCID [RIGCTLD]
#
# No real radio is used. Part of the tests runs Hamlib's rigctld with its
# dummy radio as "the radio", through a proxy that records what tcid sends and
# can break the link.
#
# Part of tcid, a TCI server for radios supported by Hamlib.
# SPDX-License-Identifier: GPL-2.0-or-later

import math
import os
import re
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from concurrent.futures import ThreadPoolExecutor

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from tciclient import Closed, Refused, TciClient  # noqa: E402

TCID = None
RIGCTLD = None

# Windows has no signals to speak of. SIGTERM there ends a program on the spot,
# which is not what a user does; this is its Ctrl-C for one program.
WINDOWS = os.name == "nt"
OWN_GROUP = subprocess.CREATE_NEW_PROCESS_GROUP if WINDOWS else 0
STOP = signal.CTRL_BREAK_EVENT if WINDOWS else signal.SIGTERM


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def wait_for(what, check, timeout=5.0):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        if check():
            return
        time.sleep(0.02)
    raise AssertionError("timed out waiting for " + what)


class Tcid:
    """A running tcid. Its log is kept for the asserts."""

    def __init__(self, *args, wait="connected"):
        self.port = free_port()
        self.lines = []
        self.proc = subprocess.Popen(
            [TCID, "-t", str(self.port)] + list(args),
            stderr=subprocess.PIPE, stdout=subprocess.DEVNULL, text=True,
            creationflags=OWN_GROUP)
        self.reader = threading.Thread(target=self._read, daemon=True)
        self.reader.start()
        if wait:
            try:
                self.wait_log(wait)
            except AssertionError:
                self.stop()     # or it would stay behind
                raise
            time.sleep(0.3)     # the first pass over the settings

    def _read(self):
        for line in self.proc.stderr:
            self.lines.append(line.rstrip())

    def has(self, text):
        return any(text in line for line in self.lines)

    def wait_log(self, text, timeout=5.0):
        try:
            wait_for(text, lambda: self.has(text), timeout)
        except AssertionError:
            raise AssertionError("no %r in %r" % (text, self.lines))

    def client(self, **kwargs):
        return TciClient(self.port, **kwargs)

    def stop(self, sig=STOP):
        if self.proc.poll() is None:
            self.proc.send_signal(sig)
        code = self.proc.wait(10)
        self.reader.join(2)
        self.proc.stderr.close()
        return code


class Radio:
    """rigctld with Hamlib's dummy radio, behind a recording proxy."""

    def __init__(self):
        self.real_port = free_port()
        self.port = free_port()
        self.rigctld = subprocess.Popen(
            # With a PTT type, so that it can say whether it is transmitting.
            [RIGCTLD, "-m", "1", "-P", "RIG", "-T", "127.0.0.1", "-t",
             str(self.real_port)],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        wait_for("rigctld", self._up)
        self.sent = []          # (time, command) from tcid to the radio
        self.unkey_answer = None    # say this to an unkey, and ignore it
        self.ptt_answer = None      # say this when asked about PTT
        self.refuse = None      # answer commands like this with an error
        self.delay = 0          # seconds the radio takes for a command
        self.cut = False
        self.links = []
        self.listener = socket.create_server(("127.0.0.1", self.port))
        threading.Thread(target=self._accept, daemon=True).start()

    def _up(self):
        try:
            socket.create_connection(("127.0.0.1", self.real_port), 1).close()
            return True
        except OSError:
            return False

    def _accept(self):
        while True:
            try:
                near, _ = self.listener.accept()
            except OSError:
                return
            if self.cut:
                near.close()
                continue
            far = socket.create_connection(("127.0.0.1", self.real_port))
            self.links += [near, far]
            threading.Thread(target=self._to_radio, args=(near, far),
                             daemon=True).start()
            threading.Thread(target=self._to_tcid, args=(far, near),
                             daemon=True).start()

    def _to_radio(self, near, far):
        try:
            for line in near.makefile("r"):
                self.sent.append((time.monotonic(), line.strip()))
                time.sleep(self.delay)
                if self.unkey_answer and is_unkey(line):
                    near.sendall(self.unkey_answer)
                    continue
                if self.refuse and re.search(self.refuse, line):
                    near.sendall(b"RPRT -9\n")
                    continue
                if self.ptt_answer and re.match(r"^(t|\\get_ptt)\b", line):
                    near.sendall(self.ptt_answer)
                    continue
                far.sendall(line.encode())
        except (OSError, ValueError):
            pass
        self._hang_up(near, far)

    def _to_tcid(self, far, near):
        try:
            while True:
                data = far.recv(65536)
                if not data:
                    break
                near.sendall(data)
        except OSError:
            pass
        self._hang_up(near, far)

    @staticmethod
    def _hang_up(*socks):
        for s in socks:
            try:
                s.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
            s.close()

    def unplug(self):
        self.cut = True
        self._hang_up(*self.links)
        self.links = []

    def plug_in(self):
        self.cut = False

    def ask(self, command):
        """Straight to the radio: what the operator does, or a look at what
        the radio is really doing."""
        with socket.create_connection(("127.0.0.1", self.real_port), 5) as s:
            s.sendall((command + "\n").encode())
            s.settimeout(5)
            answer = s.recv(4096).decode()
            s.sendall(b"q\n")
        return answer.strip()

    def on_air(self):
        answer = self.ask("t")
        if answer not in ("0", "1", "2", "3"):
            raise AssertionError("the simulated radio said %r" % answer)
        return answer != "0"

    def commands(self, pattern):
        return [c for _, c in self.sent if re.search(pattern, c)]

    def close(self):
        self.listener.close()
        self._hang_up(*self.links)
        self.rigctld.terminate()
        self.rigctld.wait(5)


def is_key(command):
    return re.match(r"^(T|\\set_ptt)\b.*\b[123]$", command.strip()) is not None


def is_unkey(command):
    return re.match(r"^(T|\\set_ptt)\b.*\b0$", command.strip()) is not None


class WithDummy(unittest.TestCase):
    """tcid driving Hamlib's dummy radio directly."""

    def setUp(self):
        self.tcid = Tcid("-m", "1")
        self.addCleanup(self.tcid.stop)

    def test_greeting(self):
        c = self.tcid.client()
        names = [x.split(":")[0] for x in c.log]
        self.assertEqual(names[0], "vfo_limits")
        self.assertEqual(names[-2:], ["start", "ready"])
        for command in ("trx_count:1", "device:Dummy", "receive_only:false",
                        "protocol:ExpertSDR3,2.1", "trx:0,false",
                        "tx_enable:0,true", "rx_nb_enable:0,false"):
            self.assertIn(command, c.log)
        for name in ("vfo", "modulation", "drive", "agc_mode", "volume",
                     "split_enable", "rit_offset", "lock"):
            self.assertIn(name, names)

    def test_every_setting(self):
        """Set, confirmed by the radio, and told to a second client."""
        a = self.tcid.client()
        b = self.tcid.client()
        for command in (
                "vfo:0,0,14074000", "vfo:0,1,14076000", "modulation:0,cw",
                "modulation:0,usb", "rx_filter_band:0,300,2700",
                "split_enable:0,true", "rit_enable:0,true",
                "rit_offset:0,120", "xit_enable:0,true", "xit_offset:0,-300",
                "lock:0,true", "drive:0,40", "agc_mode:0,fast",
                "agc_mode:0,normal", "rx_nb_enable:0,true",
                "rx_nr_enable:0,true", "rx_anf_enable:0,true",
                "rx_apf_enable:0,true", "rx_nf_enable:0,true",
                "sql_enable:0,true", "volume:-12", "rx_volume:0,0,-6",
                "mute:true", "mon_enable:true", "mon_volume:-20",
                "cw_macros_speed:28", "split_enable:0,false",
                "rx_nb_enable:0,false"):
            with self.subTest(command=command):
                start = len(b.log)
                a.ask(command + ";", command)
                b.wait(command, start=start)
                name = command.split(":")[0]
                first = command.split(":")[1].split(",")
                query = {"vfo": ":%s" % ",".join(first[:2]),
                         "rx_volume": ":0,0"}.get(
                             name, "" if len(first) == 1 else ":0")
                a.ask(name + query + ";", command)

    def test_dds_sets_the_dial(self):
        c = self.tcid.client()
        c.ask("dds:0,7074000;", "vfo:0,0,7074000")
        c.wait("tx_frequency:7074000")

    def test_unsupported(self):
        c = self.tcid.client()
        c.ask("modulation:0,usb;", "modulation:0,usb")
        c.ask("modulation:0,digu;", "modulation:0,usb")
        c.ask("rx_bin_enable:0,true;", "rx_bin_enable:0,false")
        for text in ("agc_gain:0,50;", "sql_level:0,-90;", "nonsense:1;",
                     "iq_start:0;", "vfo:3,0;", "tune_drive:0,10;"):
            self.assertEqual(c.silent(text), [], text)

    def test_tune_does_not_key(self):
        c = self.tcid.client()
        c.ask("tune:0,true;", "tune:0,false")
        self.assertEqual(c.silent("tune:0,true;", about="trx"), [])

    def test_key_and_unkey(self):
        a = self.tcid.client()
        b = self.tcid.client()
        a.ask("trx:0,true;", "trx:0,true")
        b.wait("trx:0,true")
        b.ask("trx:0,true;", "trx:0,true")      # the real state, not a grant
        a.ask("trx:0,false;", "trx:0,false")
        b.wait("trx:0,false", start=b.log.index("trx:0,true"))

    def test_second_client_is_refused(self):
        a = self.tcid.client()
        b = self.tcid.client()
        a.ask("trx:0,true;", "trx:0,true")
        b.send("trx:0,true;")
        b.run(0.3)
        b.drop()
        # Had b been given the transmitter, its leaving would unkey.
        start = len(a.log)
        a.run(1.0)
        self.assertNotIn("trx:0,false", a.log[start:])
        a.ask("trx:0;", "trx:0,true")

    def test_tci_audio_source_is_refused(self):
        c = self.tcid.client()
        c.ask("trx:0,true,tci;", "trx:0,false")
        c.run(0.5)
        self.assertNotIn("trx:0,true", c.log)

    def test_smeter(self):
        c = self.tcid.client()
        c.send("rx_sensors_enable:true,100;")
        c.run(1.5)
        level = c.last("rx_sensors")
        self.assertRegex(level or "", r"^rx_sensors:0,-?\d+\.\d$")
        self.assertRegex(c.last("rx_channel_sensors"), r"^[a-z_]+:0,0,-?\d+")

    def test_cw_text(self):
        c = self.tcid.client()
        c.ask("modulation:0,cw;cw_macros_speed:40;", "cw_macros_speed:40")
        c.ask("cw_macros:0,E;", "cw_macros_empty:0")
        c.send("cw_macros:0,VVV VVV VVV VVV VVV VVV;")
        c.run(0.3)
        c.ask("cw_macros_stop;", "cw_macros_empty:0", timeout=1.0)

    def test_message_framing(self):
        c = self.tcid.client()
        start = len(c.log)
        c.send_split("vfo:0,0,140", "00000;drive:0,33;")
        c.wait("vfo:0,0,14000000", start=start)
        c.wait("drive:0,33", start=start)
        c.send_binary(b"\0" * 5000)
        c.ask("digl_offset;", "digl_offset:0")
        c.ask("x" * 3000 + ":1;digu_offset;", "digu_offset:0")
        # No ";": nothing is done, and nothing of it is kept.
        c.send("vfo:0,0,2100")
        c.ask("0000;trx:0;", "trx:0,false")
        c.run(0.4)
        self.assertNotIn("vfo:0,0,21000000", c.log)

    def test_huge_message_is_cut_off(self):
        c = self.tcid.client()
        with self.assertRaises((Closed, OSError)):
            c.send("a" * 100000)
            c.run(1)
            c.run(1)
        self.tcid.client().ask("trx:0;", "trx:0,false")

    def test_many_clients(self):
        clients = [self.tcid.client() for _ in range(32)]
        with self.assertRaises((Closed, Refused, OSError)):
            self.tcid.client()
        clients[0].send("vfo:0,0,7123000;")
        for c in clients:
            c.wait("vfo:0,0,7123000")
        clients.pop().drop()
        wait_for("a free place", lambda: self.tcid.has("disconnected"))
        self.tcid.client()

    def test_web_pages(self):
        port = self.tcid.port
        for origin in ("https://example.com", "null",
                       "http://127.0.0.1.example.com"):
            with self.assertRaises((Refused, OSError)):
                self.tcid.client(origin=origin)
        with self.assertRaises((Refused, OSError)):
            self.tcid.client(origin="http://evil.example:%d" % port,
                             host_header="evil.example:%d" % port)
        self.tcid.client(origin="http://127.0.0.1:%d" % port)

    def test_spinning_the_dial(self):
        """A fast knob must not build up a queue, nor lose its last step."""
        c = self.tcid.client()
        for i in range(500):
            c.send("vfo:0,0,%d;" % (14000000 + i * 10))
        c.wait("vfo:0,0,14004990", timeout=3)
        c.run(0.5)
        self.assertEqual(c.last("vfo"), "vfo:0,0,14004990")


class CommandLine(unittest.TestCase):
    def run_tcid(self, *args):
        return subprocess.run([TCID] + list(args), capture_output=True,
                              text=True, timeout=10)

    def test_errors(self):
        for args, text in ((["-m", "999998"], "no radio model"),
                           ([], "no radio given"),
                           (["-m", "abc"], "must be a number"),
                           (["-m", "1", "-t", "0"], "must be a number"),
                           (["-m", "1", "-C", "nonsense=1"],
                            "does not accept"),
                           (["-m", "1", "stray"], "unexpected argument"),
                           (["-m", "1", "-P", "nonsense"],
                            "does not accept ptt_type"),
                           (["-m", "1", "-D", "nonsense"],
                            "does not accept dcd_type"),
                           (["-f", "/nonexistent"], "can't read")):
            with self.subTest(args=args):
                done = self.run_tcid(*args)
                self.assertNotEqual(done.returncode, 0)
                self.assertIn(text, done.stderr)

    def test_information(self):
        self.assertIn("Dummy", self.run_tcid("-l").stdout)
        self.assertIn("Hamlib", self.run_tcid("-V").stdout)
        self.assertIn("50002", self.run_tcid("-h").stdout)

    def test_connection_options(self):
        """The ones with rigctld's names reach Hamlib."""
        out = self.run_tcid("-m", "3073", "-r", "/dev/radio", "-s", "9600",
                            "-c", "148", "-p", "/dev/ptt", "-P", "RTS",
                            "-d", "/dev/dcd", "-D", "DSR", "-L").stdout
        for name, value in (("rig_pathname", "/dev/radio"),
                            ("serial_speed", "9600"), ("civaddr", "148"),
                            ("ptt_pathname", "/dev/ptt"), ("ptt_type", "RTS"),
                            ("dcd_pathname", "/dev/dcd"),
                            ("dcd_type", "DSR")):
            self.assertRegex(out, r'(?m)^%s: "%s"$' % (name, value))

    def test_port_in_use(self):
        first = Tcid("-m", "1")
        self.addCleanup(first.stop)
        done = self.run_tcid("-m", "1", "-t", str(first.port))
        self.assertEqual(done.returncode, 1)
        self.assertIn("can't listen on port %d" % first.port, done.stderr)

    def test_settings_file(self):
        with tempfile.TemporaryDirectory() as folder:
            name = os.path.join(folder, "tcid.conf")
            with open(name, "w") as f:
                f.write("[tcid]\nport = 1\n[radio]\nmodel = 6\npoll = 50\n")
            tcid = Tcid("-f", name)     # -t overrides the port
            self.addCleanup(tcid.stop)
            c = tcid.client()
            self.assertIn("device:Dummy No VFO", c.log)
            # This one can't be asked whether it is transmitting.
            c.ask("trx:0,true;", "trx:0,true")
            c.ask("trx:0,false;", "trx:0,false")

    def test_two_radios_are_refused(self):
        with tempfile.TemporaryDirectory() as folder:
            name = os.path.join(folder, "tcid.conf")
            with open(name, "w") as f:
                f.write("[radio]\nmodel = 1\n[radio]\nmodel = 6\n")
            done = self.run_tcid("-f", name)
        self.assertEqual(done.returncode, 2)
        self.assertIn("supports one radio", done.stderr)

    def test_listens_only_here_by_default(self):
        tcid = Tcid("-m", "1")
        self.addCleanup(tcid.stop)
        self.assertTrue(tcid.has("this computer only"))
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
            try:
                s.connect(("192.0.2.1", 9))     # sends nothing
                address = s.getsockname()[0]
            except OSError:
                self.skipTest("no network")
        with self.assertRaises(OSError):
            socket.create_connection((address, tcid.port), 1)

    def test_both_addresses_of_localhost(self):
        """WSJT-X tries only the first one, and that is often ::1."""
        try:
            with socket.socket(socket.AF_INET6) as s:
                s.bind(("::1", 0))
        except OSError:
            self.skipTest("no IPv6")
        tcid = Tcid("-m", "1")
        self.addCleanup(tcid.stop)
        if tcid.has("not listening on ::1"):
            self.skipTest("libwebsockets without IPv6")
        a = tcid.client(host="::1")
        b = tcid.client(host="127.0.0.1")
        a.ask("vfo:0,0,14074000;", "vfo:0,0,14074000")
        b.wait("vfo:0,0,14074000")
        # A page from elsewhere is refused here too.
        with self.assertRaises((Refused, OSError)):
            tcid.client(host="::1", origin="https://example.com")

    @unittest.skipUnless(os.environ.get("TCID_TEST_NETWORK"),
                         "set TCID_TEST_NETWORK=1 to run it: a firewall may "
                         "ask whether to allow tcid")
    def test_listens_where_told(self):
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
            s.connect(("192.0.2.1", 9))         # sends nothing
            address = s.getsockname()[0]
        everywhere = Tcid("-m", "1", "-T", "all")
        self.addCleanup(everywhere.stop)
        everywhere.client(host=address)
        one = Tcid("-m", "1", "-T", address)
        self.addCleanup(one.stop)
        one.client(host=address)
        with self.assertRaises(OSError):
            socket.create_connection(("127.0.0.1", one.port), 1)


class WithRadio(unittest.TestCase):
    """tcid and a separate radio, whose side of things can be seen."""

    def setUp(self):
        if not RIGCTLD:
            self.skipTest("rigctld not found")
        self.radio = Radio()
        self.addCleanup(self.radio.close)

    def start(self, *args):
        tcid = Tcid("-m", "2", "-r", "127.0.0.1:%d" % self.radio.port, *args)
        self.addCleanup(tcid.stop)
        return tcid

    def test_nothing_is_changed_by_connecting(self):
        tcid = self.start()
        c = tcid.client()
        c.run(2)
        changes = self.radio.commands(r"^([A-SU-Z]|T|\\set_)\b")
        self.assertEqual(changes, [])
        c.drop()

    def test_operator_at_the_radio(self):
        c = self.start().client()
        self.radio.ask("F 21074000")
        c.wait("vfo:0,0,21074000")
        self.radio.ask("U NB 1")
        c.wait("rx_nb_enable:0,true", timeout=5)
        self.radio.ask("T 1")
        c.wait("trx:0,true")
        # The operator's transmission is left alone.
        c.send("trx:0,true;")
        c.run(0.4)
        c.drop()
        time.sleep(0.6)
        self.assertTrue(self.radio.on_air())
        self.assertEqual([x for _, x in self.radio.sent if is_key(x)], [])

    def test_transmit_reaches_the_radio(self):
        c = self.start().client()
        c.ask("trx:0,true;", "trx:0,true")
        self.assertTrue(self.radio.on_air())
        c.ask("trx:0,false;", "trx:0,false")
        self.assertFalse(self.radio.on_air())

    def test_transmissions_are_logged(self):
        """Without -v: the request, the start and the confirmed end."""
        tcid = self.start()
        c = tcid.client()
        c.ask("trx:0,true;", "trx:0,true")
        c.run(0.5)
        c.ask("trx:0,false;", "trx:0,false")
        tcid.wait_log("receiving again")
        mine = [x.split(" ", 1)[1] for x in tcid.lines if "transmitting" in x
                or "receiving" in x]
        self.assertEqual(mine[0], "client 1 asks to start transmitting")
        self.assertRegex(mine[1], r": transmitting$")
        self.assertEqual(mine[2], "client 1 asks to stop transmitting")
        self.assertRegex(mine[3], r": receiving again after 0\.[5-9] s, "
                         r"confirmed 0\.\d\d s after the request$")
        self.assertEqual(len(mine), 4)
        c.ask("trx:0,false;", "trx:0,false")
        tcid.wait_log("it was not transmitting, confirmed")

    def test_a_late_unkey_says_why(self):
        """The radio is still busy with an earlier command."""
        tcid = self.start()
        c = tcid.client()
        c.ask("trx:0,true;", "trx:0,true")
        self.radio.delay = 0.8
        c.run(1.0)
        c.send("trx:0,false;")
        tcid.wait_log("waiting for an earlier command")
        self.radio.delay = 0

    def test_client_drops_while_transmitting(self):
        c = self.start().client()
        c.ask("trx:0,true;", "trx:0,true")
        c.drop()
        wait_for("the unkey", lambda: not self.radio.on_air(), 1.0)

    def test_link_dies_while_transmitting(self):
        """The socket stays open but nothing answers, as when Wi-Fi drops."""
        c = self.start("-v").client()
        c.ask("trx:0,true;", "trx:0,true")
        # As long as the client answers, it may go on.
        c.run(5)
        self.assertGreaterEqual(c.pings, 3)
        self.assertTrue(self.radio.on_air())
        silent_from = time.monotonic()
        wait_for("the unkey", lambda: not self.radio.on_air(), 6.0)
        took = time.monotonic() - silent_from
        self.assertGreater(took, 1.5)
        self.assertLess(took, 4.5)

    def test_stopping_unkeys(self):
        for sig in (STOP,) if WINDOWS else (signal.SIGTERM, signal.SIGINT):
            with self.subTest(signal=sig):
                tcid = self.start()
                c = tcid.client()
                c.ask("trx:0,true;", "trx:0,true")
                self.assertEqual(tcid.stop(sig), 0)
                self.assertFalse(self.radio.on_air())

    def check_repeated_unkey(self, answer):
        tcid = self.start()
        c = tcid.client()
        c.ask("trx:0,true;", "trx:0,true")
        self.radio.unkey_answer = answer
        start = len(c.log)
        c.send("trx:0,false;")
        c.run(1.0)
        self.assertNotIn("trx:0,false", c.log[start:])  # no false report
        self.assertGreater(
            len([x for _, x in self.radio.sent if is_unkey(x)]), 3)
        self.assertTrue(tcid.has("did not confirm the unkey"))
        self.radio.unkey_answer = None
        c.wait("trx:0,false", start=start)
        self.assertFalse(self.radio.on_air())

    def test_radio_refuses_to_unkey(self):
        self.check_repeated_unkey(b"RPRT -9\n")

    def test_radio_only_says_it_unkeyed(self):
        self.check_repeated_unkey(b"RPRT 0\n")

    def test_radio_stops_saying_whether_it_transmits(self):
        """It did before, so "not available" is no proof of an unkey."""
        c = self.start().client()
        c.run(0.5)
        c.ask("trx:0,true;", "trx:0,true")
        c.run(0.5)
        self.radio.ptt_answer = b"RPRT -11\n"
        self.radio.unkey_answer = b"RPRT 0\n"
        start = len(c.log)
        c.send("trx:0,false;")
        c.run(1.0)
        self.assertNotIn("trx:0,false", c.log[start:])
        self.radio.ptt_answer = self.radio.unkey_answer = None
        c.wait("trx:0,false", start=start)
        self.assertFalse(self.radio.on_air())

    def test_unkey_overtakes_a_waiting_key(self):
        """The radio is slow, and the key is still queued when its unkey
        comes: it must not be carried out afterwards."""
        c = self.start().client()
        self.radio.delay = 0.2
        c.run(0.5)
        c.send("trx:0,true;trx:0,false;")
        c.run(2.0)
        ptt = [x for _, x in self.radio.sent if is_key(x) or is_unkey(x)]
        self.assertTrue(ptt and is_unkey(ptt[-1]), ptt)
        self.assertFalse(self.radio.on_air())

    def test_radio_unplugged_while_transmitting(self):
        tcid = self.start()
        c = tcid.client()
        c.ask("trx:0,true;", "trx:0,true")
        self.radio.unplug()
        c.wait("tx_enable:0,false", timeout=15)
        self.assertTrue(self.radio.on_air())
        mark = len(self.radio.sent)
        lost = len(c.log)
        self.radio.plug_in()
        wait_for("the unkey", lambda: not self.radio.on_air(), 15)
        c.wait("tx_enable:0,true", timeout=5, start=lost)
        c.wait("trx:0,false", timeout=5, start=lost)
        # The unkey went before any other change.
        changes = [x for _, x in self.radio.sent[mark:]
                   if re.match(r"^([A-Z]|\\set_)\b", x)]
        self.assertTrue(is_unkey(changes[0]), changes[:3])

    def test_radio_comes_back(self):
        tcid = self.start()
        c = tcid.client()
        self.radio.unplug()
        c.wait("tx_enable:0,false", timeout=15)
        c.ask("trx:0,true;", "trx:0,false")
        lost = len(c.log)
        self.radio.plug_in()
        c.wait("tx_enable:0,true", timeout=15, start=lost)
        c.ask("vfo:0,0,18100000;", "vfo:0,0,18100000")

    def test_starts_without_the_radio(self):
        self.radio.cut = True
        tcid = Tcid("-m", "2", "-r", "127.0.0.1:%d" % self.radio.port,
                    wait="can't open")
        self.addCleanup(tcid.stop)
        c = tcid.client()
        self.assertIn("tx_enable:0,false", c.log)
        self.radio.plug_in()
        c.wait("tx_enable:0,true", timeout=15)


def tone_level(samples, hz, rate):
    """How much of one frequency there is: 1.0 for a full-scale sine."""
    step = 2 * math.pi * hz / rate
    real = sum(x * math.cos(step * i) for i, x in enumerate(samples))
    imag = sum(x * math.sin(step * i) for i, x in enumerate(samples))
    return 2 * math.hypot(real, imag) / len(samples)


POWER = r"^(L|\\set_level)\b.*RFPOWER "


class WithSound(unittest.TestCase):
    """The simulated sound device: a 1000 Hz tone comes in, and what goes out
    is measured."""

    def setUp(self):
        if not RIGCTLD:
            self.skipTest("rigctld not found")
        self.radio = Radio()
        self.addCleanup(self.radio.close)

    def start(self, *args, audio="dummy"):
        tcid = Tcid("-m", "2", "-r", "127.0.0.1:%d" % self.radio.port,
                    "--audio", audio, *args)
        self.addCleanup(tcid.stop)
        return tcid

    def powers(self):
        return [float(c.split()[-1]) for c in self.radio.commands(POWER)]

    def order(self):
        """Power changes, keying and unkeying, as the radio got them."""
        found = []
        for _, c in list(self.radio.sent):
            if re.search(POWER, c):
                found.append(round(float(c.split()[-1]), 3))
            elif is_key(c):
                found.append("key")
            elif is_unkey(c):
                found.append("unkey")
        return found

    @staticmethod
    def play(c, hz=1500.0, level=0.5):
        """Answers every request for audio with a steady tone."""
        at = [0]

        def answer(h):
            n = h.length // h.channels
            out = []
            for i in range(n):
                x = level * math.sin(2 * math.pi * hz * (at[0] + i) / h.rate)
                out += [x] * h.channels
            at[0] += n
            c.send_audio(h, out)
        c.on_chrono = answer

    def test_receive(self):
        c = self.start().client()
        self.assertIn("audio_samplerate:48000", c.log)
        c.run(0.3)
        self.assertEqual(c.frames, [])
        c.ask("audio_samplerate:12000;", "audio_samplerate:12000")
        c.ask("audio_stream_sample_type:int16;",
              "audio_stream_sample_type:int16")
        c.ask("audio_stream_channels:1;", "audio_stream_channels:1")
        c.send("audio_start:0;")
        c.run(3.0)
        first, last = c.frames[0][0], c.frames[-1][0]
        self.assertEqual([h.count for _, h, _ in c.frames],
                         list(range(len(c.frames))))
        self.assertEqual({(h.type, h.rate, h.format, h.channels, h.length,
                           len(d)) for _, h, d in c.frames},
                         {(1, 12000, 0, 1, 512, 1024)})
        rate = 512 * (len(c.frames) - 1) / (last - first)
        self.assertAlmostEqual(rate, 12000, delta=400)
        x = [v / 32768 for _, _, d in c.frames[1:9]
             for v in struct.unpack("<512h", d)]
        self.assertAlmostEqual(tone_level(x, 1000, 12000), 0.1, delta=0.002)
        c.send("audio_stop:0;")
        c.run(0.2)
        n = len(c.frames)
        c.run(0.3)
        self.assertEqual(len(c.frames), n)

    def test_transmit(self):
        tcid = self.start()
        c = tcid.client()
        other = tcid.client()
        c.ask("audio_samplerate:24000;", "audio_samplerate:24000")
        c.send("audio_start:0;")
        self.play(c)
        c.run(0.3)
        self.assertTrue(c.frames)
        c.ask("trx:0,true,tci;", "trx:0,true")
        other.wait("trx:0,true")
        c.run(0.1)
        n = len(c.frames)
        c.run(2.0)
        during = [h for _, h, _ in c.frames[n:]]
        self.assertEqual({h.type for h in during}, {3})
        self.assertAlmostEqual(sum(h.length // 2 for h in during), 48000,
                               delta=4000)
        self.assertEqual(other.frames, [])
        n = len(c.frames)
        c.ask("trx:0,false;", "trx:0,false")
        tcid.wait_log("sound: sent")
        line = [x for x in tcid.lines if "sound: sent" in x][0]
        self.assertRegex(line, r"sent (1\.9|2\.\d)\d s of audio, "
                               r"peak -6\.0 dB, 0 ms missing")
        # Receiving again, and counting from the start.
        c.run(0.7)
        later = [h.count for _, h, _ in c.frames[n:] if h.type == 1]
        self.assertEqual(later, list(range(len(later))))
        self.assertTrue(later)
        self.assertEqual(self.order(), ["key", "unkey"])

    def test_like_wsjtx(self):
        """What WSJT-X 3 does (TCITransceiver.cpp), with its time limits. Its
        transmit frames are twice as long as they say, and the channel count
        is whatever was in its memory."""
        tcid = self.start()
        c = tcid.client()
        for name in ("start", "protocol:ExpertSDR3,2.1"):
            self.assertIn(name, c.log)
        c.send("split_enable:0,false;")
        c.ask("audio_start:0;", "audio_start:0", timeout=0.5)
        c.send("rx_sensors_enable:false,500;tx_sensors_enable:false,500;")
        c.ask("vfo:0,0,14074000;", "vfo:0,0,14074000", timeout=2)
        c.run(0.5)
        self.assertEqual({(h.type, h.rate, h.format, h.length, len(d))
                          for _, h, d in c.frames},
                         {(1, 48000, 3, 2048, 8192)})
        at = [0]
        junk = [1, 0, 2, 0x7F3A, 0xFFFFFFFF]

        def answer(h):
            out = []
            for i in range(h.length // 2):
                x = 0.5 * math.sin(2 * math.pi * 1500 * (at[0] + i) / h.rate)
                out += [x, x]
            at[0] += h.length // 2
            channels = junk[(at[0] // 1024) % len(junk)]
            c.send_binary(struct.pack("<9I", 0, h.rate, h.format, 0, 0,
                                      h.length, 2, channels, 0) + bytes(28)
                          + struct.pack("<%df" % len(out), *out)
                          + struct.pack("<f", 0.99) * len(out))
        c.on_chrono = answer
        c.ask("trx:0,true,tci;", "trx:0,true", timeout=1)
        c.run(1.5)
        c.ask("trx:0,false,tci;", "trx:0,false", timeout=1)
        tcid.wait_log("peak -6.0 dB, 0 ms missing")
        c.ask("audio_stop:0;", "audio_stop:0", timeout=0.5)

    def test_audio_of_others_is_ignored(self):
        tcid = self.start()
        c = tcid.client()
        other = tcid.client()
        c.ask("trx:0,true,tci;", "trx:0,true")
        c.run(0.2)
        h = [h for _, h, _ in c.frames if h.type == 3][0]
        for _ in range(10):
            other.send_audio(h, [0.9] * 2048)
        c.run(0.3)
        c.ask("trx:0,false;", "trx:0,false")
        tcid.wait_log("sent 0.00 s of audio, peak -99.0 dB")

    def test_leaving_unkeys(self):
        tcid = self.start()
        c = tcid.client()
        self.play(c)
        c.ask("trx:0,true,tci;", "trx:0,true")
        c.run(0.3)
        c.drop()
        wait_for("the unkey", lambda: not self.radio.on_air(), 2)
        tcid.wait_log("sound: sent")

    def test_tune(self):
        tcid = self.start()
        c = tcid.client()
        other = tcid.client()
        c.ask("drive:0,40;", "drive:0,40")
        c.ask("tune_drive:0;", "tune_drive:0,10")
        c.ask("tune_drive:0,12;", "tune_drive:0,12")
        other.run(0.3)
        self.radio.sent.clear()
        start = len(other.log)
        c.ask("tune:0,true;", "tune:0,true")
        other.wait("tune:0,true")
        self.assertTrue(self.radio.on_air())
        c.run(1.0)
        c.ask("tune_drive:0,15;", "tune_drive:0,15")
        c.run(0.7)
        c.ask("tune:0,false;", "tune:0,false")
        other.wait("tune:0,false", start=start)
        self.assertFalse(self.radio.on_air())
        self.assertEqual(self.order(), [0.12, "key", 0.15, "unkey", 0.4])
        # The tune power is never mistaken for the operator's setting.
        other.run(1.0)
        self.assertNotIn("drive", [x.split(":")[0]
                                   for x in other.log[start:]])
        tcid.wait_log("s of tone, peak -6.0 dB")

    def test_first_tune_is_at_low_power(self):
        c = self.start().client()
        c.ask("drive:0,100;", "drive:0,100")
        self.radio.sent.clear()
        c.ask("tune:0,true;", "tune:0,true")
        c.ask("tune:0,false;", "tune:0,false")
        wait_for("the power", lambda: len(self.order()) == 4)
        self.assertEqual(self.order(), [0.1, "key", "unkey", 1.0])

    def test_tune_limit(self):
        with tempfile.TemporaryDirectory() as folder:
            name = os.path.join(folder, "tcid.conf")
            with open(name, "w") as f:
                f.write("[tcid]\ntune_limit = 1\n")
            tcid = self.start("-f", name)
        c = tcid.client()
        c.ask("drive:0,40;", "drive:0,40")
        c.ask("tune:0,true;", "tune:0,true")
        began = time.monotonic()
        c.wait("tune:0,false", timeout=3, start=len(c.log))
        self.assertAlmostEqual(time.monotonic() - began, 1.0, delta=0.4)
        self.assertFalse(self.radio.on_air())
        wait_for("the power", lambda: abs(self.powers()[-1] - 0.4) < 0.001)
        tcid.wait_log("the longest allowed")

    def test_split_is_noticed_soon(self):
        c = self.start().client()
        for command, told in (("S 1 VFOB", "true"), ("S 0 VFOA", "false")) * 2:
            start = len(c.log)
            self.radio.ask(command)
            c.wait("split_enable:0," + told, timeout=0.8, start=start)
        self.radio.sent.clear()
        c.run(2.0)
        self.assertGreater(len(self.radio.commands(r"^(s|\\get_split_vfo)\b")), 6)

    def test_power_changed_while_tuning(self):
        c = self.start().client()
        c.ask("drive:0,40;tune_drive:0,10;", "drive:0,40")
        c.ask("tune:0,true;", "tune:0,true")
        c.ask("drive:0,60;", "drive:0,60")
        self.assertAlmostEqual(self.powers()[-1], 0.1, places=3)
        c.ask("tune:0,false;", "tune:0,false")
        c.run(0.5)
        self.assertAlmostEqual(self.powers()[-1], 0.6, places=3)

    def comes_back(self, end):
        tcid = self.start()
        c = tcid.client()
        c.ask("drive:0,40;tune_drive:0,10;", "drive:0,40")
        c.ask("tune:0,true;", "tune:0,true")
        self.assertAlmostEqual(self.powers()[-1], 0.1, places=3)
        end(tcid, c)
        wait_for("the power", lambda: abs(self.powers()[-1] - 0.4) < 0.001, 3)
        self.assertFalse(self.radio.on_air())

    def test_power_comes_back_when_the_client_leaves(self):
        self.comes_back(lambda tcid, c: c.drop())

    def test_power_comes_back_after_trx(self):
        self.comes_back(lambda tcid, c: c.ask("trx:0,false;", "tune:0,false"))

    def test_power_comes_back_when_tcid_stops(self):
        self.comes_back(lambda tcid, c: tcid.stop())

    def test_power_comes_back_when_the_operator_unkeys(self):
        self.comes_back(lambda tcid, c: self.radio.ask("T 0"))

    def test_no_tuning_without_the_tune_power(self):
        c = self.start().client()
        c.ask("drive:0,40;tune_drive:0,10;", "drive:0,40")
        self.radio.sent.clear()
        self.radio.refuse = POWER
        c.ask("tune:0,true;", "tune:0,false")
        c.run(0.5)
        self.assertNotIn("key", self.order())
        # The radio says it still has its own power, so all else is fine.
        c.ask("trx:0,true;", "trx:0,true")
        c.ask("trx:0,false;", "trx:0,false")

    def test_no_keying_while_the_power_is_stuck(self):
        c = self.start().client()
        c.ask("drive:0,40;tune_drive:0,10;", "drive:0,40")
        c.ask("tune:0,true;", "tune:0,true")
        self.radio.refuse = POWER
        c.ask("tune:0,false;", "tune:0,false")
        self.radio.sent.clear()
        c.ask("trx:0,true;", "trx:0,false")
        self.assertNotIn("key", self.order())
        self.radio.refuse = None
        self.radio.sent.clear()
        wait_for("the power", lambda: 0.4 in self.order())
        c.run(0.3)
        c.ask("trx:0,true;", "trx:0,true")
        c.ask("trx:0,false;", "trx:0,false")

    def test_not_in_cw(self):
        c = self.start().client()
        c.ask("modulation:0,cw;", "modulation:0,cw")
        c.ask("tune:0,true;", "tune:0,false")
        self.assertEqual(self.order(), [])

    def test_missing_device(self):
        tcid = self.start(audio="no such device")
        tcid.wait_log("found no device to transmit to")
        tcid.wait_log("found no device to receive from")
        c = tcid.client()
        c.send("audio_start:0;")
        c.ask("trx:0,true,tci;", "trx:0,false")
        c.ask("tune:0,true;", "tune:0,false")
        c.run(0.3)
        self.assertEqual(self.order(), [])
        self.assertEqual(c.frames, [])


class CivRadio:
    """A radio with Icom-style CAT that lacks many settings, modeled on a
    Xiegu X6200 with OpenX6X00 firmware. What it lacks it refuses."""

    def __init__(self):
        self.lock = threading.Lock()
        self.hz = [14074000, 7074000]
        self.mode = [1, 1]
        self.ptt = 0
        self.ptt_at = 0
        self.ptt_lag = 0        # seconds it still says "receiving" once keyed
        self.ptt_slips = 0      # how often it will say so later on
        self.levels = {1: 128, 0x0A: 128}
        self.funcs = {0x22: 0, 0x40: 0}
        self.width = 0x31
        self.width_can_be_set = False
        self.acknowledges = True    # says OK to a new level, ...
        self.obeys = True           # ... and changes it
        self.delay = 0          # seconds before each answer
        self.asked = []
        self.listener = socket.create_server(("127.0.0.1", 0))
        self.port = self.listener.getsockname()[1]
        threading.Thread(target=self._serve, daemon=True).start()

    def count(self, start):
        with self.lock:
            return len([x for x in self.asked if x.startswith(start)])

    def _serve(self):
        while True:
            try:
                sock, _ = self.listener.accept()
            except OSError:
                return
            buf = b""
            while True:
                try:
                    data = sock.recv(4096)
                except OSError:
                    break
                if not data:
                    break
                buf += data
                while b"\xfd" in buf:
                    frame, buf = buf.split(b"\xfd", 1)
                    body = frame.lstrip(b"\xfe")[2:]
                    time.sleep(self.delay)
                    with self.lock:
                        self.asked.append(body.hex(" "))
                        answer = self._answer(body)
                    sock.sendall(frame + b"\xfd" + b"\xfe\xfe\xe0\xa4"
                                 + answer + b"\xfd")

    @staticmethod
    def _bcd(value, size):
        digits = "%0*d" % (size * 2, value)
        return bytes(int(digits[i:i + 2], 16) for i in range(0, size * 2, 2))

    def _answer(self, body):
        ok, no = b"\xfb", b"\xfa"
        c, rest = body[0], body[1:]
        if c in (0x03, 0x25):
            vfo = rest[0] if c == 0x25 else 0
            if len(rest) > 1:
                self.hz[vfo] = int(rest[1:][::-1].hex())
                return ok
            return body + self._bcd(self.hz[vfo], 5)[::-1]
        if c == 0x05:
            self.hz[0] = int(rest[::-1].hex())
            return ok
        if c == 0x04:
            return body + bytes([self.mode[0], 1])
        if c == 0x06:
            self.mode[0] = rest[0]
            return ok
        if c == 0x26:
            if len(rest) > 1:
                self.mode[rest[0]] = rest[1]
                return ok
            return body + bytes([self.mode[rest[0]], 0, 1])
        if c == 0x19:
            return body + b"\xa4"
        if c == 0x1A and rest[:1] == b"\x03":
            if len(rest) == 1:
                return body + bytes([self.width])
            if not self.width_can_be_set:
                return no
            self.width = rest[1]
            return ok
        if c == 0x1C and rest[:1] == b"\x00":
            if len(rest) > 1:
                if rest[1] and not self.ptt:
                    self.ptt_at = time.monotonic()
                self.ptt = rest[1]
                return ok
            if time.monotonic() - self.ptt_at < self.ptt_lag:
                return body + b"\0"
            if self.ptt and self.ptt_slips:
                self.ptt_slips -= 1
                return body + b"\0"
            return body + bytes([self.ptt])
        if c == 0x15 and rest in (b"\x02", b"\x11", b"\x12"):
            return body + self._bcd(60, 2)
        for group, values in ((0x14, self.levels), (0x16, self.funcs)):
            if c == group and rest[0] in values:
                size = 2 if c == 0x14 else 1
                if len(rest) > 1:
                    if self.obeys:
                        values[rest[0]] = int(rest[1:].hex())
                    return ok if self.acknowledges else body
                return body + self._bcd(values[rest[0]], size)
        return no

    def close(self):
        self.listener.close()


class WithPlainRadio(unittest.TestCase):
    """tcid and a radio that lacks many settings."""

    def setUp(self):
        self.radio = CivRadio()
        self.addCleanup(self.radio.close)
        self.tcid = Tcid("-m", "3091", "-r", "127.0.0.1:%d" % self.radio.port)
        self.addCleanup(self.tcid.stop)

    def test_operator_is_followed(self):
        c = self.tcid.client()
        c.run(1.5)
        self.radio.hz[0] = 14100000
        c.wait("vfo:0,0,14100000", timeout=1.5)
        self.radio.mode[0] = 3
        c.wait("modulation:0,cw", timeout=1.5)
        self.radio.ptt = 1
        c.wait("trx:0,true", timeout=1.5)
        self.radio.ptt = 0
        c.wait("trx:0,false", timeout=1.5, start=c.log.index("trx:0,true"))

    def test_moving_dial_is_followed_closely(self):
        """On a slow link the frequency gets half of the questions while the
        operator turns the dial, and no more than its share otherwise."""
        c = self.tcid.client()
        c.run(1.5)
        self.radio.delay = 0.04

        def watch(moving):
            with self.radio.lock:
                self.radio.asked.clear()
            start = len(c.log)
            end = time.monotonic() + 15
            asked = []
            # By questions, not by time: a busy computer asks fewer.
            while len(asked) < 45 and time.monotonic() < end:
                if moving:
                    self.radio.hz[0] += 10
                c.run(0.04)
                with self.radio.lock:
                    asked = list(self.radio.asked)
            steps = len([x for x in c.log[start:]
                         if x.startswith("vfo:0,0,")])
            return asked.count("25 00") / len(asked), steps, asked

        still, _, _ = watch(False)
        share, steps, asked = watch(True)
        print("still %.2f moving %.2f steps %d" % (still, share, steps),
              file=sys.stderr)
        self.assertLess(still, 0.3)
        self.assertGreater(share, 0.4)
        self.assertGreater(steps, 16)
        # Nothing important is forgotten meanwhile.
        self.assertGreater(asked.count("1c 00"), 2)
        self.assertGreater(asked.count("26 00"), 2)
        c.wait("vfo:0,0,%d" % self.radio.hz[0], timeout=1)
        c.run(2)
        self.assertLess(watch(False)[0], 0.3)

    def start_in_cw(self):
        self.radio.mode[0] = 3
        c = self.tcid.client()
        c.wait("modulation:0,cw")
        c.run(0.6)
        return c, c.last("rx_filter_band")

    def test_refused_filter(self):
        """Hamlib says it worked, and goes on repeating the wrong width."""
        c, real = self.start_in_cw()
        for _ in range(2):
            start = len(c.log)
            c.ask("rx_filter_band:0,-250,250;", real)
            c.run(1.0)
            self.assertNotIn("rx_filter_band:0,-250,250", c.log[start:])
        # It was found out once. After that the radio isn't bothered.
        self.assertEqual(self.radio.count("1a 03 "), 1)
        opened = self.radio.count("19 00")
        c.ask("rx_filter_band:0,-100,100;", real)
        self.assertEqual(self.radio.count("19 00"), opened)
        # And everything else still works.
        c.ask("vfo:0,0,14030000;", "vfo:0,0,14030000")
        c.ask("trx:0,true;", "trx:0,true")
        c.ask("trx:0,false;", "trx:0,false")

    def test_filter_that_can_be_set(self):
        self.radio.width_can_be_set = True
        c, _ = self.start_in_cw()
        c.ask("rx_filter_band:0,-250,250;", "rx_filter_band:0,-250,250")
        opened = self.radio.count("19 00")
        c.ask("rx_filter_band:0,-150,150;", "rx_filter_band:0,-150,150")
        c.run(1.0)
        self.assertEqual(c.last("rx_filter_band"),
                         "rx_filter_band:0,-150,150")
        self.assertEqual(self.radio.count("19 00"), opened)

    def test_filter_is_not_tried_while_transmitting(self):
        c, real = self.start_in_cw()
        c.ask("trx:0,true;", "trx:0,true")
        opened = self.radio.count("19 00")
        c.ask("rx_filter_band:0,-250,250;", real)
        c.run(0.5)
        self.assertEqual(self.radio.count("1a 03 "), 0)
        self.assertEqual(self.radio.count("19 00"), opened)
        self.assertEqual(self.radio.ptt, 1)
        c.ask("trx:0,false;", "trx:0,false")

    def test_refused_settings_are_left_alone(self):
        c = self.tcid.client()
        c.run(4)
        refused = "16 41"       # automatic notch
        before = self.radio.count(refused)
        self.assertLessEqual(before, 4)
        useful = self.radio.count("16 22")
        c.run(1.5)
        self.assertEqual(self.radio.count(refused), before)
        self.assertGreater(self.radio.count("16 22"), useful)
        # A setting it doesn't have is off, and can't be turned on.
        self.assertIsNone(c.last("rx_anf_enable"))
        c.ask("rx_anf_enable:0;", "rx_anf_enable:0,false")
        c.ask("rx_anf_enable:0,true;", "rx_anf_enable:0,false")

    def test_key_and_unkey(self):
        c = self.tcid.client()
        c.ask("trx:0,true;", "trx:0,true")
        self.assertEqual(self.radio.ptt, 1)
        c.ask("trx:0,false;", "trx:0,false")
        self.assertEqual(self.radio.ptt, 0)


class SlowToConfirm(unittest.TestCase):
    """An IC-7100 transmitted, but went on saying that it was receiving."""

    def setUp(self):
        self.radio = CivRadio()
        self.addCleanup(self.radio.close)
        self.tcid = Tcid("-m", "3091", "-r", "127.0.0.1:%d" % self.radio.port,
                         "--audio", "dummy")
        self.addCleanup(self.tcid.stop)
        self.c = self.tcid.client()

    def transmit(self, seconds):
        start = len(self.c.log)
        WithSound.play(self.c)
        self.c.ask("trx:0,true,tci;", "trx:0,true")
        self.c.run(seconds)
        return [x for x in self.c.log[start:] if x.startswith("trx:")]

    def test_late(self):
        self.radio.ptt_lag = 1.0
        self.assertEqual(self.transmit(2.0), ["trx:0,true"])
        self.assertEqual(self.radio.ptt, 1)
        self.c.ask("trx:0,false;", "trx:0,false")
        self.assertEqual(self.radio.ptt, 0)
        self.tcid.wait_log("sound: sent")
        line = [x for x in self.tcid.lines if "sound: sent" in x][0]
        self.assertRegex(line, r"sent (1\.9|2\.\d)\d s of audio")

    def test_late_and_the_client_leaves(self):
        self.radio.ptt_lag = 1.0
        self.transmit(0.7)
        self.c.drop()
        wait_for("the unkey", lambda: not self.radio.ptt, 2)

    def test_one_wrong_answer(self):
        self.transmit(0.8)
        self.radio.ptt_slips = 1
        start = len(self.c.log)
        self.c.run(0.8)
        self.assertEqual(self.radio.ptt_slips, 0)
        self.assertNotIn("trx:0,false", self.c.log[start:])
        self.assertEqual(self.radio.ptt, 1)

    def test_never(self):
        """Then it isn't left on the air: it may be there all the same."""
        self.radio.ptt_lag = 60
        self.assertEqual(self.transmit(3.0), ["trx:0,true", "trx:0,false"])
        self.assertEqual(self.radio.ptt, 0)
        self.tcid.wait_log("never said that it was transmitting")
        # Nor is the transmitter still taken.
        self.radio.ptt_lag = 0
        other = self.tcid.client()
        other.ask("trx:0,true;", "trx:0,true")
        other.drop()
        wait_for("the unkey", lambda: not self.radio.ptt, 2)

    def test_operator_unkeys(self):
        self.transmit(0.8)
        self.radio.ptt = 0
        self.c.wait("trx:0,false", timeout=1.5)
        self.tcid.wait_log("sound: sent")


class PlainRadioTuning(unittest.TestCase):
    """The same radio, with sound."""

    def setUp(self):
        self.radio = CivRadio()
        self.addCleanup(self.radio.close)

    def tune(self):
        tcid = Tcid("-m", "3091", "-r", "127.0.0.1:%d" % self.radio.port,
                    "--audio", "dummy")
        self.addCleanup(tcid.stop)
        c = tcid.client()
        c.ask("tune_drive:0,10;", "tune_drive:0,10")
        return c

    def test_tune_without_an_acknowledgement(self):
        """OpenX6X00 changes its power, but answers with the command."""
        self.radio.acknowledges = False
        c = self.tune()
        c.ask("tune:0,true;", "tune:0,true")
        self.assertEqual(self.radio.levels[0x0A], 25)
        c.ask("tune:0,false;", "tune:0,false")
        wait_for("the power", lambda: self.radio.levels[0x0A] == 128)
        self.assertEqual(self.radio.ptt, 0)

    def test_no_tune_if_the_power_did_not_change(self):
        self.radio.obeys = False
        c = self.tune()
        c.ask("tune:0,true;", "tune:0,false")
        c.run(0.5)
        self.assertEqual(self.radio.count("1c 00 01"), 0)


class FlexRadio:
    """The little of a FlexRadio that tcid and Hamlib's SmartSDR driver use.
    That driver reports success whether or not anything reached the radio."""

    HANDLE = 0x12345678
    PROGRAM = 0x11951D95        # the program that has the slice
    PROGRAM_ID = "0F0A-TEST"

    def __init__(self, dax=0, refuse=None):
        self.hz = 14074000
        self.mode = "USB"
        self.xmit = 0
        self.sent = []          # (time, command), without the pings
        self.links = []
        self.away = False
        self.closed = False
        self.slice_dax = dax
        self.tx_dax = 0         # of the program that has the slice
        self.bound = []         # connections that joined it
        self.blank_key = False  # keyed by one that didn't
        self.streams = {}       # id: [type, channel, (host, port), tx]
        self.refuse = refuse    # answer commands like this with an error
        self.deaf = 0           # ignore this many unkeys
        self.skip = 0           # lose this many packets, once
        self.mic_on_air = False
        self.heard = []         # what was transmitted
        self.counts = []
        self.lock = threading.RLock()
        # Hamlib insists on this port. Another test may be using it.
        end = time.monotonic() + 100
        while True:
            try:
                self.listener = socket.create_server(("127.0.0.1", 4992))
                break
            except OSError:
                if time.monotonic() > end:
                    raise unittest.SkipTest("port 4992 is in use")
                time.sleep(0.2)
        self.udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.udp.bind(("127.0.0.1", 4991))
        for work in (self._accept, self._play, self._listen):
            threading.Thread(target=work, daemon=True).start()

    def commands(self, pattern):
        return [c for _, c in self.sent if re.search(pattern, c)]

    def _accept(self):
        while True:
            try:
                sock, _ = self.listener.accept()
            except OSError:
                return
            if self.closed:
                sock.close()
                return
            if self.away:
                sock.close()
                continue
            self.links.append(sock)
            threading.Thread(target=self._serve, args=(sock,),
                             daemon=True).start()

    def _tell(self, text, only=None, but=None):
        for sock in [only] if only else list(self.links):
            if sock is but:
                continue
            try:
                sock.sendall(("S%X|%s\n" % (self.HANDLE, text)).encode())
            except OSError:
                pass

    def _slice(self):
        return ("slice 0 in_use=1 RF_frequency=%.6f mode=%s filter_lo=0 "
                "filter_hi=2800 dax=%d dax_clients=0 tx=1 client_handle=0x%X"
                % (self.hz / 1e6, self.mode, self.slice_dax, self.PROGRAM))

    def _interlock(self):
        return ("interlock tx_client_handle=0x00000000 state=%s reason= "
                "source= tx_allowed=1"
                % ("TRANSMITTING" if self.xmit else "READY"))

    def _transmit(self, sock):
        """Settings are kept for each program. Whoever hasn't joined one sees
        a blank set."""
        bound = sock in self.bound
        return ("transmit freq=14.074000 rfpower=%d dax=%d mic_selection=MIC"
                % (50 if bound else 0, self.tx_dax if bound else 0))

    def _serve(self, sock):
        port = [None]
        try:
            sock.sendall(b"V1.4.0.0\nH12345678\n")
            for line in sock.makefile("r"):
                number, _, command = line.strip().partition("|")
                with self.lock:
                    self._command(sock, port, number[1:], command)
        except (OSError, ValueError):
            pass

    def _command(self, sock, port, number, command):
        word = command.split()
        if command != "ping":
            self.sent.append((time.monotonic(), command))
        if self.refuse and re.search(self.refuse, command):
            sock.sendall(("R%s|50000016|\n" % number).encode())
            return
        body = ""
        later = []
        if command.startswith("client udpport"):
            port[0] = (sock.getpeername()[0], int(word[2]))
        elif command.startswith("sub slice"):
            later = [(self._slice(), sock)]
        elif command.startswith("sub tx"):
            later = [(self._transmit(sock), sock),
                     ("transmit band 5 band_name=20 rfpower=100 dax=0", sock),
                     (self._interlock(), sock)]
        elif command.startswith("sub client"):
            later = [("client 0x%X connected local_ptt=1 client_id=%s "
                      "program=AetherSDR station=test"
                      % (self.PROGRAM, self.PROGRAM_ID), sock)]
        elif command == "client bind client_id=" + self.PROGRAM_ID:
            self.bound.append(sock)
            later = [(self._transmit(sock), sock)]
        elif command.startswith("slice tune"):
            self.hz = round(float(word[3]) * 1e6)
        elif command.startswith("slice set 0 mode="):
            self.mode = command.split("=")[1]
        elif command.startswith("slice set 0 dax="):
            self.slice_dax = int(command.split("=")[1])
        elif command.startswith("transmit set dax="):
            if sock in self.bound:
                self.tx_dax = int(command[-1])
        elif command.startswith("stream create"):
            kind = re.search("type=([a-z_]+)", command)[1]
            channel = re.search("dax_channel=([0-9]+)", command)
            new = 0x04000000 + len(self.sent)
            self.streams[new] = [kind, int(channel[1]) if channel else 0,
                                 port[0], 0]
            body = "%X" % new
            later = [("stream 0x%08X type=%s tx=0" % (new, kind), None)]
        elif command.startswith("stream remove"):
            self.streams.pop(int(word[2], 16), None)
        elif command.startswith("stream set"):
            self.streams[int(word[2], 16)][3] = int(command[-1])
        elif word[0] == "xmit":
            if word[1] == "0" and self.deaf:
                self.deaf -= 1
            else:
                self.xmit = int(word[1])
                self.blank_key |= self.xmit and sock not in self.bound
                later = [(self._interlock(), None)]
        sock.sendall(("R%s|0|%s\n" % (number, body)).encode())
        for text, only in later:
            self._tell(text, only)
        if command.startswith(("slice tune", "slice set")):
            # Everyone but the one who changed it hears of it.
            self._tell(self._slice(), but=sock)

    def _play(self):
        """A 1000 Hz tone on every receive stream, 24 kHz stereo."""
        start = time.monotonic()
        n = 0
        while not self.closed:
            data = b"".join(
                struct.pack(">f", 0.25 * math.sin(
                    2 * math.pi * 1000 * (n * 128 + i) / 24000)) * 2
                for i in range(128))
            with self.lock:
                if self.xmit and not (self.tx_dax and any(
                        s[0] == "dax_tx" and s[3]
                        for s in self.streams.values())):
                    self.mic_on_air = True
                for number, s in self.streams.items():
                    if s[0] == "dax_rx" and s[1] == self.slice_dax and s[2]:
                        if self.skip:
                            self.skip -= 1
                            continue
                        self.udp.sendto(struct.pack(
                            ">7I", 0x38D00000 | (n & 15) << 16 | 263, number,
                            0x1C2D, 0x534C03E3, 0, 0, 0) + data, s[2])
            n += 1
            time.sleep(max(0, start + n * 128 / 24000 - time.monotonic()))

    def _listen(self):
        while True:
            try:
                data, _ = self.udp.recvfrom(9000)
            except OSError:
                return
            if self.closed:
                return
            if len(data) < 16:
                continue
            head, number, oui, kind = struct.unpack(">4I", data[:16])
            stream = self.streams.get(number)
            if (stream and stream[0] == "dax_tx" and oui == 0x1C2D
                    and kind == 0x534C0123 and len(data) == 284
                    and (head & 0xFFFF) * 4 == len(data) and self.xmit):
                self.counts.append(head >> 16 & 15)
                self.heard += [v / 32768 for v in
                               struct.unpack(">128h", data[28:])]

    def drop(self):
        self.away = True
        for sock in self.links:
            try:
                sock.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
            sock.close()
        self.links = []

    def close(self):
        # Linux keeps a port as long as a thread is waiting on it, so wake
        # them first.
        self.closed = True
        self.drop()
        try:
            socket.create_connection(("127.0.0.1", 4992), 1).close()
            self.udp.sendto(b"", ("127.0.0.1", 4991))
        except OSError:
            pass
        time.sleep(0.05)
        self.listener.close()
        self.udp.close()


class WithFlex(unittest.TestCase):
    def test_lost_connection(self):
        radio = FlexRadio()
        self.addCleanup(radio.close)
        tcid = Tcid("-m", "23005", "-r", "localhost")
        self.addCleanup(tcid.stop)
        c = tcid.client()
        c.ask("vfo:0,0,14100000;", "vfo:0,0,14100000")
        self.assertEqual(radio.hz, 14100000)
        c.ask("trx:0,true;", "trx:0,true")
        c.ask("trx:0,false;", "trx:0,false")
        self.assertFalse(radio.blank_key)

        # Nothing may be confirmed once the radio has gone.
        lost = len(c.log)
        radio.drop()
        c.wait("tx_enable:0,false", start=lost, timeout=3)
        c.send("vfo:0,0,14200000;")
        c.run(0.5)
        self.assertNotIn("vfo:0,0,14200000", c.log)
        c.ask("trx:0,true;", "trx:0,false")
        back = len(c.log)
        radio.away = False
        c.wait("tx_enable:0,true", start=back, timeout=10)
        c.ask("vfo:0,0,14200000;", "vfo:0,0,14200000")
        self.assertEqual(radio.hz, 14200000)

        # It goes while transmitting: unkeyed as soon as it is back, and not
        # reported before that.
        c.ask("trx:0,true;", "trx:0,true")
        self.assertEqual(radio.xmit, 1)
        lost = len(c.log)
        radio.drop()
        c.send("trx:0,false;")
        c.run(1.5)
        self.assertNotIn("trx:0,false", c.log[lost:])
        self.assertEqual(radio.xmit, 1)
        radio.away = False
        c.wait("trx:0,false", start=lost, timeout=10)
        self.assertEqual(radio.xmit, 0)


class FlexAudio(unittest.TestCase):
    """Audio straight from and to the radio, with no sound device."""

    def start(self, wait="receiving slice A", **kwargs):
        self.radio = FlexRadio(**kwargs)
        self.addCleanup(self.radio.close)
        self.tcid = Tcid("-m", "23005", "-r", "localhost", "--audio", "radio")
        self.addCleanup(self.tcid.stop)
        self.tcid.wait_log(wait)
        self.tcid.wait_log("SmartSDR Slice A: connected")   # Hamlib's part
        c = self.tcid.client()
        c.ask("tx_enable:0;", "tx_enable:0,true")
        c.ask("audio_samplerate:24000;", "audio_samplerate:24000")
        c.ask("audio_stream_channels:1;", "audio_stream_channels:1")
        return c

    def test_receive(self):
        c = self.start(dax=3)
        c.ask("audio_start:0;", "audio_start:0")
        c.run(1.0)
        self.radio.skip = 5
        c.run(1.5)
        x = [v for _, _, d in c.frames
             for v in struct.unpack("<%df" % (len(d) // 4), d)]
        seconds = c.frames[-1][0] - c.frames[0][0]
        self.assertAlmostEqual(len(x) / seconds, 24000, delta=1200)
        self.assertAlmostEqual(tone_level(x[4800:14400], 1000, 24000), 0.25,
                               delta=0.003)
        # The lost packets are silence, and what follows is still in step.
        still = max((len(m) for m in re.findall(
            "1+", "".join("01"[abs(v) < 1e-6] for v in x))), default=0)
        self.assertAlmostEqual(still, 5 * 128, delta=60)
        late = x[36000:45600]
        step = 2 * math.pi * 1000 / 24000
        whole = [a for a in (x[4800:14400], late)]
        phase = [math.atan2(sum(v * math.cos(step * i)
                                for i, v in enumerate(a)),
                            sum(v * math.sin(step * i)
                                for i, v in enumerate(a))) for a in whole]
        self.assertAlmostEqual(phase[0], phase[1], delta=0.05)
        # The channel was there already, so it isn't tcid's to change.
        self.tcid.stop()
        self.assertEqual(self.radio.commands("slice set"), [])
        self.assertEqual(self.radio.streams, {})

    def test_channel_of_its_own(self):
        c = self.start()
        self.assertEqual(self.radio.slice_dax, 1)
        c.ask("audio_start:0;", "audio_start:0")
        c.run(0.5)
        self.assertTrue(c.frames)
        self.tcid.stop()
        self.assertEqual(self.radio.slice_dax, 0)
        self.assertEqual(self.radio.commands("transmit|xmit"), [])
        self.assertFalse(self.tcid.has("error"))

    def test_transmit(self):
        c = self.start(dax=1)
        WithSound.play(c)
        for turn in range(2):
            self.radio.heard.clear()
            c.ask("trx:0,true,tci;", "trx:0,true")
            c.run(1.2)
            c.ask("trx:0,false;", "trx:0,false")
            self.assertEqual(self.radio.xmit, 0)
            x = self.radio.heard[4800:19200]
            self.assertEqual(len(x), 14400)
            self.assertAlmostEqual(tone_level(x, 1500, 24000), 0.5,
                                   delta=0.003)
            wait_for("the microphone", lambda: self.radio.tx_dax == 0)
        self.assertFalse(self.radio.mic_on_air)
        self.assertFalse(self.radio.blank_key)
        n = self.radio.counts
        self.assertGreater(sum((b - a) & 15 == 1 for a, b in zip(n, n[1:])),
                           len(n) - 3)
        self.assertEqual(len(self.radio.commands("type=dax_tx")), 1)
        self.assertTrue(self.tcid.has("peak -6.0 dB, 0 ms missing"))

    def test_never_the_microphone(self):
        for refuse in ("transmit set dax=1", "stream create type=dax_tx",
                       "stream set"):
            with self.subTest(refuse=refuse):
                c = self.start(dax=1)
                self.radio.refuse = refuse
                c.ask("trx:0,true,tci;", "trx:0,false", timeout=4)
                c.run(0.3)
                wait_for("the radio's own setting",
                         lambda: self.radio.tx_dax == 0, 4)
                c.run(0.3)
                self.assertEqual(self.radio.commands("xmit 1"), [])
                self.tcid.stop()
                self.radio.close()

    def test_no_keying_with_the_blank_settings(self):
        c = self.start(dax=1, refuse="client bind")
        c.ask("trx:0,true,tci;", "trx:0,false", timeout=4)
        c.ask("trx:0,true;", "trx:0,false", timeout=4)
        c.ask("tune:0,true;", "tune:0,false", timeout=4)
        self.assertEqual(self.radio.commands("xmit 1"), [])
        self.assertTrue(self.radio.streams)     # receiving is no problem

    def test_dax_was_on_already(self):
        """AetherSDR does that in a digital mode. It isn't tcid's to undo."""
        c = self.start(dax=1)
        self.radio.tx_dax = 1
        self.tcid.stop()
        self.radio.sent.clear()
        self.tcid = Tcid("-m", "23005", "-r", "localhost", "--audio", "radio")
        self.addCleanup(self.tcid.stop)
        self.tcid.wait_log("receiving slice A")
        self.tcid.wait_log("SmartSDR Slice A: connected")
        c = self.tcid.client()
        c.ask("tx_enable:0;", "tx_enable:0,true")
        c.ask("trx:0,true,tci;", "trx:0,true")
        c.ask("trx:0,false;", "trx:0,false")
        self.tcid.stop()
        self.assertEqual(self.radio.commands("transmit set"), [])
        self.assertEqual(self.radio.tx_dax, 1)

    def test_unkey_while_getting_ready(self):
        c = self.start(dax=1)
        self.radio.refuse = "transmit set dax=1"
        c.send("trx:0,true,tci;")
        c.run(0.3)
        c.send("trx:0,false;")
        self.radio.refuse = None
        c.run(2.5)
        self.assertEqual(self.radio.xmit, 0)
        self.assertEqual(self.radio.commands("xmit 1"), [])
        self.assertEqual(self.radio.tx_dax, 0)

    def test_unkey_is_what_the_radio_says(self):
        """Hamlib's driver would call the first try a success."""
        c = self.start(dax=1)
        c.ask("trx:0,true,tci;", "trx:0,true")
        self.radio.deaf = 5
        start = len(c.log)
        c.send("trx:0,false;")
        c.run(0.3)
        self.assertEqual(self.radio.xmit, 1)
        self.assertNotIn("trx:0,false", c.log[start:])
        c.wait("trx:0,false", start=start)
        self.assertEqual(self.radio.xmit, 0)

    def test_tune_and_stop(self):
        c = self.start(dax=1)
        c.ask("tune:0,true;", "tune:0,true")
        c.run(0.6)
        self.assertAlmostEqual(tone_level(self.radio.heard[2400:12000], 1500,
                                          24000), 0.5, delta=0.003)
        self.tcid.stop()
        self.assertEqual(self.radio.xmit, 0)
        self.assertEqual(self.radio.tx_dax, 0)
        self.assertFalse(self.radio.mic_on_air)

    def test_only_for_a_flex(self):
        done = subprocess.run([TCID, "-m", "1", "--audio", "radio"],
                              capture_output=True, text=True, timeout=10)
        self.assertNotEqual(done.returncode, 0)
        self.assertIn("only for a FlexRadio", done.stderr)


class SmartCat:
    """A SmartSDR CAT port, answering as AetherSDR's does."""

    def __init__(self, vfo_b=False):
        self.hz = {"FA": 14074000, "FB": 14076000 if vfo_b else None}
        self.mode = "9"         # DIGU
        self.power = 40
        self.width = 1
        self.xmit = 0
        self.deaf = 0           # ignore this many unkeys
        self.sent = []
        self.lock = threading.Lock()
        self.listener = socket.create_server(("127.0.0.1", 0))
        self.port = self.listener.getsockname()[1]
        threading.Thread(target=self._accept, daemon=True).start()

    def _accept(self):
        while True:
            try:
                sock, _ = self.listener.accept()
            except OSError:
                return
            threading.Thread(target=self._serve, args=(sock,),
                             daemon=True).start()

    def _serve(self, sock):
        buf = b""
        with sock:
            while True:
                try:
                    data = sock.recv(4096)
                    if not data:
                        return
                    buf += data
                    while b";" in buf:
                        command, buf = buf.split(b";", 1)
                        with self.lock:
                            answer = self._answer(command.decode().strip())
                        if answer:
                            sock.sendall(answer.encode())
                except OSError:
                    return

    def _answer(self, c):
        self.sent.append((time.monotonic(), c))
        name = c[:4] if c.startswith("ZZ") else c[:2]
        arg = c[len(name):]
        if name in self.hz:
            if self.hz[name] is None:
                return "?;"
            if arg:
                self.hz[name] = int(arg)
                return None
            return "%s%011d;" % (name, self.hz[name])
        if name == "MD":
            if arg:
                self.mode = arg
                return None
            return "MD%s;" % self.mode
        if name == "ZZPC":
            if arg:
                self.power = int(arg)
                return None
            return "ZZPC%03d;" % self.power
        if name in ("ZZFI", "ZZFJ"):
            if arg:
                self.width = int(arg)
                return None
            return "%s%02d;" % (name, self.width)
        if name == "TX":
            self.xmit = 1
            return None
        if name == "RX":
            if self.deaf:
                self.deaf -= 1
                return None
            self.xmit = 0
            return None
        if name == "ZZTX":
            if not arg:
                return "ZZTX%d;" % self.xmit
            self.xmit = int(arg)
            return None
        fixed = {"ID": "ID905;", "KS": "KS030;", "AI": "AI0;",
                 "IF": "IF%011d00010+000000000%d%s0000000;"
                       % (self.hz["FA"], self.xmit, self.mode)}
        if arg:
            return None if name == "AI" else "?;"
        return fixed.get(name, "?;")

    def count(self, pattern):
        return len([c for _, c in self.sent if re.search(pattern, c)])

    def close(self):
        self.listener.close()


class WithSmartCat(unittest.TestCase):
    """Control through a SmartSDR CAT port, audio through DAX devices."""

    def start(self, *args, audio="dummy24", **kwargs):
        self.radio = SmartCat(**kwargs)
        self.addCleanup(self.radio.close)
        self.tcid = Tcid("-m", "2036", "-r", "127.0.0.1:%d" % self.radio.port,
                         "--audio", audio, "--tx-modes", "data", *args)
        self.addCleanup(self.tcid.stop)
        return self.tcid.client()

    def test_one_vfo(self):
        """Hamlib would ask for the other one for nine seconds, with
        everything else waiting."""
        c = self.start()
        for wanted in (True, False) * 3:
            word = str(wanted).lower()
            began = time.monotonic()
            c.ask("trx:0,%s;" % word, "trx:0," + word)
            # Not a measurement: the computer may be busy.
            self.assertLess(time.monotonic() - began, 1.2)
            self.assertEqual(self.radio.xmit, wanted)
        c.run(2)
        asked = self.radio.count("^FB$")
        dial = self.radio.count("^FA$")
        c.run(2)
        self.assertEqual((asked, self.radio.count("^FB$")), (1, 1))
        self.assertGreater(self.radio.count("^FA$") - dial, 6)
        self.assertEqual(c.last("channels_count"), "channels_count:1")

    def test_unkey_is_confirmed_by_the_radio(self):
        """Hamlib remembers for half a second what the radio said last, which
        was that it isn't transmitting."""
        c = self.start()
        c.run(1)
        for _ in range(4):
            c.ask("trx:0,true,tci;", "trx:0,true")
            self.radio.deaf = 3
            start = len(c.log)
            c.send("trx:0,false;")
            while "trx:0,false" not in c.log[start:]:
                c.run(0.02)
            self.assertEqual((self.radio.xmit, self.radio.deaf), (0, 0))
            c.run(0.3)

    def test_one_unkey_is_enough(self):
        """With Hamlib's memory of "transmitting", about one in five is sent
        again."""
        c = self.start()
        for i in range(16):
            c.run(0.13 + 0.03 * i)
            c.ask("trx:0,true,tci;", "trx:0,true")
            c.run(0.4)
            c.ask("trx:0,false;", "trx:0,false")
        self.assertEqual(self.radio.count("^RX$"), 16)

    def test_connecting_changes_nothing(self):
        c = self.start()
        c.run(2)
        self.assertEqual([x for _, x in self.radio.sent
                          if len(x) > (4 if x.startswith("ZZ") else 2)
                          and x != "AI0"], [])
        for command in ("modulation:0,digu", "drive:0,40",
                        "vfo:0,0,14074000"):
            self.assertIn(command, c.log)

    def test_settings(self):
        c = self.start(vfo_b=True)
        c.ask("vfo:0,0,14080000;", "vfo:0,0,14080000")
        c.ask("vfo:0,1,14090000;", "vfo:0,1,14090000")
        c.ask("modulation:0,lsb;", "modulation:0,lsb")
        c.ask("drive:0,25;", "drive:0,25")
        self.assertEqual(self.radio.hz, {"FA": 14080000, "FB": 14090000})
        self.assertEqual((self.radio.mode, self.radio.power), ("1", 25))
        self.radio.hz["FA"] = 14081000          # the operator
        c.wait("vfo:0,0,14081000")

    def test_audio(self):
        c = self.start()
        c.ask("audio_samplerate:12000;audio_stream_channels:1;",
              "audio_stream_channels:1")
        c.ask("audio_start:0;", "audio_start:0")
        c.run(1.2)
        x = [v for _, _, d in c.frames[1:]
             for v in struct.unpack("<%df" % (len(d) // 4), d)][:9600]
        self.assertAlmostEqual(tone_level(x, 1000, 12000), 0.1, delta=0.001)
        rest = [v - 0 for v in x]
        power = 2 * sum(v * v for v in rest) / len(rest)
        self.assertAlmostEqual(math.sqrt(power), 0.1, delta=0.001)
        WithSound.play(c)
        c.ask("trx:0,true,tci;", "trx:0,true")
        c.run(1.0)
        c.ask("trx:0,false;", "trx:0,false")
        self.assertEqual(self.radio.xmit, 0)
        self.tcid.wait_log("peak -6.0 dB, 0 ms missing")

    def test_tune(self):
        c = self.start()
        c.ask("tune_drive:0,5;", "tune_drive:0,5")
        c.ask("tune:0,true;", "tune:0,true")
        self.assertEqual((self.radio.power, self.radio.xmit), (5, 1))
        c.run(0.5)
        c.ask("tune:0,false;", "tune:0,false")
        self.assertEqual(self.radio.xmit, 0)
        wait_for("the power", lambda: self.radio.power == 40)

    def test_never_the_microphone(self):
        """The slice transmits DAX audio only in a data mode."""
        c = self.start()
        c.ask("modulation:0,usb;", "modulation:0,usb")
        c.ask("trx:0,true,tci;", "trx:0,false")
        c.ask("tune:0,true;", "tune:0,false")
        self.assertEqual(self.radio.count("^(TX|ZZTX1)"), 0)
        c.ask("modulation:0,digu;", "modulation:0,digu")
        c.ask("trx:0,true,tci;", "trx:0,true")
        start = len(c.log)
        self.radio.mode = "2"                   # the operator picks USB
        c.wait("trx:0,false", start=start, timeout=2)
        self.assertEqual(self.radio.xmit, 0)


class KenwoodPower(unittest.TestCase):
    def test_reading_never_changes_it(self):
        """Hamlib's driver finds the range by setting 0 and 255."""
        radio = SmartCat()
        self.addCleanup(radio.close)
        tcid = Tcid("-m", "2014", "-r", "127.0.0.1:%d" % radio.port,
                    wait=None)
        self.addCleanup(tcid.stop)
        wait_for("the poll", lambda: radio.count("^FA$") > 3, 15)
        time.sleep(2)
        self.assertEqual(radio.count("^PC"), 0)


def all_tests(suite):
    for item in suite:
        if isinstance(item, unittest.TestSuite):
            yield from all_tests(item)
        else:
            yield item.id().split(".", 1)[1]


def run_apart(name):
    """Most of a test is waiting, so each runs in a process of its own."""
    # Also for test_spec.py, which borrows this.
    done = subprocess.run([sys.executable, os.path.abspath(sys.argv[0]), TCID,
                           RIGCTLD or "-", name],
                          capture_output=True, text=True, timeout=120)
    return name, done.returncode, done.stderr


def main():
    global TCID, RIGCTLD
    TCID = os.path.abspath(sys.argv[1])
    if len(sys.argv) > 2 and os.path.exists(sys.argv[2]):
        RIGCTLD = sys.argv[2]
    if len(sys.argv) > 3:
        unittest.main(argv=[sys.argv[0]] + sys.argv[3:])
    names = list(all_tests(unittest.defaultTestLoader.loadTestsFromModule(
        sys.modules["__main__"])))
    failed = 0
    jobs = int(os.environ.get("TCID_TEST_JOBS", 8))     # fewer if it is slow
    with ThreadPoolExecutor(jobs) as pool:
        for name, code, output in pool.map(run_apart, names):
            skipped = "skipped" in output
            print("%-6s %s" % ("FAILED" if code else
                               "skip" if skipped else "ok", name), flush=True)
            if code:
                failed += 1
                print(output)
    print("%d tests, %d failed" % (len(names), failed))
    sys.exit(failed != 0)


if __name__ == "__main__":
    main()
