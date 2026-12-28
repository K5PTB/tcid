# Getting started with tcid

This gets your radio on FT8 through tcid, step by step. First build tcid as the
[README](README.md) describes.

The commands are for macOS and Linux. On Windows, write `tcid.exe` in place of
`build/tcid`.

## Before you start

**tcid is an early version. Stay at the radio while it transmits, and be ready to
switch it off.** Make your first transmissions at low power into a dummy load.

Connect the radio by USB, switch it on, and close other programs that control it.

## 1. Try it without a radio

    build/tcid -m 1 --audio dummy

This is a simulated radio. You should see `Dummy: connected`. Ctrl-C stops tcid.

## 2. Find three things

**The model number**, in Hamlib's list of radios:

    build/tcid -l

It is long. To search it, use `build/tcid -l | grep 7300`, or on Windows
`tcid.exe -l | findstr 7300`.

**The serial port** the radio is on:

| System | Where to look | Looks like |
|---|---|---|
| macOS | `ls /dev/cu.*` | `/dev/cu.usbserial-11210` |
| Linux | `ls /dev/serial/by-id/` | `/dev/serial/by-id/usb-...` or `/dev/ttyUSB0` |
| Windows | Device Manager, under Ports | `COM3` |

Some radios show two ports. If one doesn't answer, try the other. On Linux, your
user usually has to be in the `dialout` group to use a serial port.

**The sound device** of the radio:

    build/tcid --list-audio

Many radios with USB call it `USB Audio CODEC`. If yours has another name, use
that, or enough of it to tell it apart.

## 3. Start tcid

This is the command for an Icom IC-7100 on Windows, all on one line. Put in your
own model number (`-m`), port (`-r`), speed (`-s`) and sound device. The speed must
match the one set in the radio's menu.

    tcid.exe -m 3070 -r COM3 -s 19200 -C rts_state=OFF -C dtr_state=OFF --audio "USB Audio CODEC"

On macOS and Linux only the program and the port look different. On a Mac:

    build/tcid -m 3070 -r /dev/cu.usbserial-11210 -s 19200 -C rts_state=OFF -C dtr_state=OFF --audio "USB Audio CODEC"

The two `-C` settings are for radios that can be keyed by the RTS or DTR line of
the serial port. They keep both lines off.

You want to see these lines. The sound device's full name differs a little from
system to system:

    listening on port 50002 (this computer only)
    sound: ready to receive from "Microphone (USB Audio CODEC )"
    sound: ready to transmit to "Speakers (USB Audio CODEC )"
    IC-7100: connected

## 4. Connect a program

### WSJT-X

This needs a version with TCI, such as 3.0. In the settings, on the Radio tab:

- **Rig:** TCI Client RX1
- **TCI server:** `127.0.0.1:50002`
- **TCI audio:** on
- **PTT method:** CAT
- **Mode:** Data/Pkt
- **Split operation:** Fake It

You don't need a virtual audio cable. The sound comes from tcid.

### AetherSDR

This needs a version that can connect to a TCI server, which isn't in a release
yet. Connect by IP, choose **TCI server** as the radio type, and give it the
address `127.0.0.1` and port 50002.

## 5. Receive first

Check that:

- the frequency in the program follows the radio's dial, and the other way round
- the mode is right
- you see signals, and FT8 decodes

## 6. Then transmit

1. Connect a dummy load and turn the power down.
2. Check which input the radio transmits from. In a data mode it is often the USB
   input, but on some radios you have to set that in a menu.
3. Send a short transmission, and watch the radio itself, not only the program.
4. Make sure that the radio goes back to receive.

tcid logs each transmission:

    client 1 asks to start transmitting
    IC-7100: transmitting
    client 1 asks to stop transmitting
    IC-7100: receiving again after 13.5 s, confirmed 0.08 s after the request

**If the radio doesn't stop,** press Ctrl-C in tcid's window: tcid takes the radio
off the air before it ends. If that doesn't work, switch the radio off.

## If something is wrong

| What you see | What to try |
|---|---|
| `can't open` the port | Is the radio on? Is it the right port? Does another program have it? |
| `no answer from the radio` | Check the model number, the speed, and the other port. |
| `found no device` | Compare the name with `--list-audio`. |
| `completely silent` | On a Mac, allow the microphone for the terminal program, in Privacy & Security. Start tcid from Terminal. |
| `too loud and distorted` | Lower the sound device's input level. |
| Little or no power | Raise the sound device's output level, and check the radio's input setting. |
| The program can't connect | Use `127.0.0.1`, not `localhost`. |

## Tell us how it went

Please open an [issue](https://github.com/K5PTB/tcid/issues), whether it worked or
not. We need to know about radios that work, too. Tell us:

- the radio, its Hamlib model number, and how it is connected
- your system, and the program you used with tcid
- what worked: frequency, mode, receive audio, transmit, S-meter, power reading
- if something went wrong, roughly when, and tcid's log

To see the log and save it too, add this to the end of the command on macOS or
Linux:

    2>&1 | tee tcid.log

On Windows, this saves it without showing it:

    2> tcid.log

`-v` logs every command as well, which helps to find a fault. Look through a log
before you post it: it can contain network addresses and callsigns.
