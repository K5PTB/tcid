# tcid

tcid is a small server that lets programs control a radio over **TCI 2.1**. It
works with the radios [Hamlib](https://github.com/Hamlib/Hamlib) supports. It
does the job of Hamlib's `rigctld`, but speaks TCI instead of rigctld's
commands.

It is being written for [AetherSDR](https://github.com/aethersdr/AetherSDR).
Other TCI programs should work too.

It also carries the radio's audio, both ways, over the same connection. A program
that uses tcid needs no sound device or virtual audio cable of its own.

**New here?** [Getting started](GETTING-STARTED.md) goes step by step from finding
your radio's settings to the first FT8 transmission.

**Status:** early. It controls one radio. WSJT-X has received and transmitted FT8
through it, both directly and through AetherSDR. These radios have been tried:

| Radio | Where tcid ran |
|---|---|
| Icom IC-7100 | macOS, Raspberry Pi 5 (Debian 13), Windows 11 |
| Xiegu X6200 | Raspberry Pi 5 |
| FLEX-6500 | macOS directly, Windows 11 through SmartSDR |

If you try another one, please say how it went in an
[issue](https://github.com/K5PTB/tcid/issues).

## Build

Get the source:

    git clone https://github.com/K5PTB/tcid.git
    cd tcid

You need CMake, Hamlib 4.6.2 or later, libwebsockets and pkg-config. On macOS:

    brew install cmake pkgconf hamlib libwebsockets

On Debian or Raspberry Pi OS (`libhamlib-utils` is for the tests):

    sudo apt install build-essential cmake pkg-config libhamlib-dev \
        libhamlib-utils libwebsockets-dev

Then:

    cmake -S . -B build
    cmake --build build

On Windows 10 or 11, with [MSYS2](https://www.msys2.org) (its MINGW64 shell):

    pacman -S mingw-w64-x86_64-gcc mingw-w64-x86_64-cmake \
        mingw-w64-x86_64-ninja mingw-w64-x86_64-pkgconf \
        mingw-w64-x86_64-libwebsockets

Hamlib isn't in MSYS2. Unpack `hamlib-w64-4.7.2.zip` from its releases, and write
a `hamlib.pc` that points to it (`Libs: -L.../lib/gcc -lhamlib`,
`Cflags: -I.../include`) into a folder named in `PKG_CONFIG_PATH`. To run outside
that shell, `tcid.exe` needs the DLLs of Hamlib, libwebsockets, libuv, OpenSSL and
GCC beside it.

## Run

    build/tcid -l                                   # list the radio models
    build/tcid -m 1                                 # Hamlib's dummy radio
    build/tcid -m 3073 -r /dev/cu.SLAB_USBtoUART -s 19200
    build/tcid -f tcid.conf                         # see tcid.conf.example

The options for the radio's connection have the names `rigctld` gives them,
including those for a separate PTT port (`-p`, `-P`). `-L` lists every Hamlib
setting of a model.

Then connect a TCI program to port **50002**. If the radio is off or unplugged,
tcid keeps trying to reach it.

tcid logs when a program asks to transmit, when the radio does, and when it has
confirmed that it receives again. `-v` logs every command too.

## Audio

Name the radio's sound device, or enough of the name to tell it apart:

    build/tcid --list-audio
    build/tcid -m 3073 -r /dev/ttyUSB0 -s 19200 --audio "USB Audio CODEC"

- Use `--audio-in` and `--audio-out` if the two have different names.
- tcid **never uses the system's default device**. If no device fits the name,
  or more than one does, it says so and keeps trying.
- On Linux it opens the sound card itself, so no other program can use the card
  at the same time, and no other program's sounds can be transmitted.
- On macOS, the system asks once whether the terminal program may use the
  microphone. That covers every sound input. If it is refused, tcid receives
  silence, and warns after 10 seconds of it.
- Levels are set in the system's sound settings (on Linux, `alsamixer`). tcid warns
  when the audio from the radio is so loud that it is distorted: lower the input
  level, and turn the card's automatic gain off. If transmitting gives little or
  no power, raise the output level.
- `--audio dummy` is a simulated device: a 1000 Hz tone comes in.

### FlexRadio

    build/tcid -m 23005 -r 192.168.1.50 --audio radio

`--audio radio` takes the audio straight from the radio over the network, and sends
it there. No DAX program or DAX sound device is needed.

- The slice must already be open in SmartSDR, AetherSDR or a Maestro. The model
  number chooses it: 23005 is slice A, 23006 slice B, up to 23012 for H.
- The radio sends a slice's audio on a DAX channel. If the slice has none, tcid
  sets a free one, and clears it when it stops.
- To transmit a program's audio, tcid turns on the radio's DAX setting for
  transmit just before keying and turns it off afterwards. If the radio doesn't
  confirm that, tcid doesn't key: the microphone would be on the air.
- Whether the radio is transmitting comes from the radio itself, with or without
  `--audio radio`. Hamlib's driver reports only what it last asked for.
- Hamlib's driver can't set the power, so `tune` goes out at the power set on the
  radio, not at its tune power.

### SmartSDR or AetherSDR, through CAT and DAX

When tcid can't reach the radio itself, as over SmartLink, it can go through the
program that does: control through its CAT port, audio through its DAX devices.
tcid has to run on the same computer, for the DAX devices.

    build/tcid -m 2036 -r 127.0.0.1:5001 \
        --audio-in "AetherSDR DAX 1" --audio-out "AetherSDR TX"

- Model 2036 is SmartSDR CAT. Use the port of the slice you want, and the DAX
  channel set on that slice. AetherSDR calls this kind of port "Flex".
- With a DAX device, a program's audio is transmitted **only in data modes** (DIGU,
  DIGL, RTTY...). In a voice mode the microphone would be on the air. If your
  program sends DAX audio in every mode, `--tx-modes any` lifts that.
- In SmartSDR, turn on DAX for transmit yourself. tcid can't see that button.
- There is no S-meter: Hamlib's driver doesn't have it.
- On Windows the DAX devices of SmartSDR 4 are called `DAX RX 1 (FlexRadio DAX)` and
  `DAX TX (FlexRadio DAX)`.
- A CAT port of SmartSDR belongs to one slice and takes one program at a time. When
  several tried it at once, it stopped answering until SmartSDR CAT was restarted.
- Make sure the DAX device is the one of the same slice. tcid can't tell.
- Tried on Windows 11 with SmartSDR 4.3 and a FLEX-6500 on the local network, both
  ways. Not yet over SmartLink. With AetherSDR, only reading through its CAT port.

### Radios with a sound card

**Check which input your radio transmits from.** tcid can't see that. Many radios
use their USB input only in a data mode, and the microphone in plain USB or LSB,
unless a menu setting changes it (on many Icoms: DATA OFF MOD).

## Transmitting, and who can connect

**tcid has no login. Any program that can connect can transmit.** By default only
programs on this computer can connect. For remote use, set `listen` to one
address, such as this computer's tailnet address, and only do so on a network you
trust.

- On Windows, give programs the address `127.0.0.1`, not `localhost`: tcid has no
  IPv6 there, and some programs (WSJT-X) try only that.
- One program transmits at a time. Any program can unkey.
- If the program that keyed the radio disconnects, or stops answering for
  3 seconds, tcid unkeys the radio.
- An unkey is repeated until the radio confirms it. Some radios can't report
  whether they are transmitting; for those, accepting the command has to do.
- If the operator is transmitting from the radio, programs can't key it.
- Web pages from other sites are refused.

## How it follows TCI 2.1

tcid adds no commands of its own.

- **Something the radio can't do** is answered with the radio's real state. If
  there is no real value, there is no answer.
- **The opening description** leaves out settings the radio doesn't have.
- **`trx:0,true,tci;`** transmits the program's own audio. Without a working sound
  device it is refused. tcid never uses the microphone instead.
- **Receive audio** pauses while the radio transmits. Both channels carry the
  same sound: the left channel of the sound device.
- **`audio_start` and `audio_stop`** are repeated to the client that sent them.
  WSJT-X waits for that.
- **`tune`** sends a 1500 Hz tone at the `tune_drive` power, then puts the
  radio's own power back. It is refused in CW, and without a sound device. It
  stops after 30 seconds (`tune_limit` in the settings file).
- **`tune_drive`** is 10% until a program sets it, or the radio's own power if that
  is lower. If the radio's power can't be set, there is no `tune_drive`, and the
  tone goes out at the power set on the radio.
- **IQ and line-out streams** are not available.
- **Filter edges** come from the mode, because Hamlib reports only a width.
- **`tx_sensors`** has no microphone level (always -100.0), and an SWR of 0.0
  means not known.
- **CW text** goes to the radio's own keyer. Speed changes inside a text (`<` and
  `>`) and joined letters (`|SK|`) are sent as plain text. A callsign can't be
  corrected once its message has been sent, and there is no `callsign_send` or
  `cw_mon`: Hamlib doesn't say what has been sent so far. `cw_macros_empty` is
  timed from the length of the text.

## Tests

    ctest --test-dir build --output-on-failure

They use only simulated radios. The server tests need Python 3 and Hamlib's
`rigctld`. One test listens on the network, which can make a firewall ask for
permission, so it runs only with `TCID_TEST_NETWORK=1` set.

One more test goes through every command of the TCI 2.1 specification with
Hamlib's dummy radio. It is not part of the run above:

    ctest --test-dir build -C spec -R spec --output-on-failure

Its table in `tests/test_spec.py` also shows what tcid does with each command.

## License

GPL-2.0-or-later. The command line follows Hamlib's `rigctld`, by Stephane
Fillod, Nate Bargmann and the Hamlib Group. `third_party/miniaudio` is
[miniaudio](https://miniaud.io) by David Reid, in the public domain or under MIT-0.
