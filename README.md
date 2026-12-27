# tcid

tcid is a small server that lets programs control a radio over **TCI 2.1**. It
works with the radios [Hamlib](https://github.com/Hamlib/Hamlib) supports. It
does the job of Hamlib's `rigctld`, but speaks TCI instead of rigctld's
commands.

It is being written for [AetherSDR](https://github.com/aethersdr/AetherSDR).
Other TCI programs should work too.

**Status:** early. It controls one radio and carries no audio yet. It has been
tested only with Hamlib's simulated radios, on macOS and on a Raspberry Pi 5
(Debian 13).

## Build

You need CMake, Hamlib 4.6.2 or later, libwebsockets and pkg-config. On macOS:

    brew install cmake pkgconf hamlib libwebsockets

On Debian or Raspberry Pi OS (`libhamlib-utils` is for the tests):

    sudo apt install build-essential cmake pkg-config libhamlib-dev \
        libhamlib-utils libwebsockets-dev

Then:

    cmake -S . -B build
    cmake --build build

## Run

    build/tcid -l                                   # list the radio models
    build/tcid -m 1                                 # Hamlib's dummy radio
    build/tcid -m 3073 -r /dev/cu.SLAB_USBtoUART -s 19200
    build/tcid -f tcid.conf                         # see tcid.conf.example

Then connect a TCI program to port **50002**. If the radio is off or unplugged,
tcid keeps trying to reach it.

## Transmitting, and who can connect

**tcid has no login. Any program that can connect can transmit.** By default only
programs on this computer can connect. For remote use, set `listen` to one
address, such as this computer's tailnet address, and only do so on a network you
trust.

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
- **`trx:0,true,tci;` is refused.** It asks to transmit the program's own audio,
  and tcid has none to send yet.
- **`tune` is refused.** It means a steady carrier, which needs audio.
- **Filter edges** come from the mode, because Hamlib reports only a width.
- **`tx_sensors`** has no microphone level (always -100.0), and an SWR of 0.0
  means not known.
- **CW text** goes to the radio's own keyer. Speed changes inside a text (`<` and
  `>`) and joined letters (`|SK|`) are sent as plain text. A callsign can't be
  corrected once its message has been sent. `cw_macros_empty` is timed from the
  length of the text.

## Tests

    ctest --test-dir build --output-on-failure

They use only simulated radios. The server tests need Python 3 and Hamlib's
`rigctld`. One test listens on the network, which can make a firewall ask for
permission, so it runs only with `TCID_TEST_NETWORK=1` set.

## License

GPL-2.0-or-later. The command line follows Hamlib's `rigctld`, by Stephane
Fillod, Nate Bargmann and the Hamlib Group.
