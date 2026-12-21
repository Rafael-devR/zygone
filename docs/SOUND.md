# Sound

How a program in the guest plays sound out of the phone. It works with and without `--takeover`. Zygone has
a speaker. The microphone is a separate part, off until the guest asks: [Microphone](#microphone).

## The pipe

`/run/zygone/speaker` in the guest is a pipe. Zygone makes it with the Wayland socket. What is written into
it comes out of the phone: 48000 Hz, stereo, signed 16 bit, little endian.

Desktops play sound through a sound server, PulseAudio or the newer PipeWire. Either one plays into that
pipe with one file in the guest. Use the one your desktop already has: `ps -e | grep -E 'pulseaudio|pipewire'`
in the guest tells which runs.

> [!WARNING]
> While the desktop is shown, Android's media volume is held at its top (see [How loud](#how-loud)), so a test
> sound at the desktop's 100 % is as loud as the phone goes. Turn the desktop's volume down first.

## PulseAudio

1. Install it in the guest: `apt install pulseaudio pulseaudio-utils` on Debian.
2. Put this file into the guest. PulseAudio then has an output named `phone` and uses it:

   ```
   # /etc/pulse/default.pa.d/zygone.pa
   .ifexists /run/zygone/speaker
   load-module module-pipe-sink file=/run/zygone/speaker sink_name=phone format=s16le rate=48000 channels=2
   set-default-sink phone
   .endif
   ```

3. Start it with the desktop. It does not start by itself for root, so a desktop started by a systemd unit, as
   on [Desktops](DESKTOPS.md#starting-a-desktop), gets one more line in its `[Service]` part:

   ```
   ExecStartPre=-/usr/bin/pulseaudio --daemonize=yes --exit-idle-time=-1
   ```

4. Test it, quietly: `paplay` with any sound file. `pactl info` says `Default Sink: phone`.

## PipeWire

1. Install it in the guest: `apt install pipewire pipewire-bin wireplumber pipewire-pulse` on Debian.
   WirePlumber connects programs to an output, and `pipewire-pulse` serves the programs and desktops that speak
   PulseAudio, Plasma's volume applet among them.
2. Put this file into the guest. PipeWire then has an output named `phone`, and WirePlumber makes it the default:

   ```
   # /etc/pipewire/pipewire.conf.d/zygone.conf
   context.modules = [
     { name = libpipewire-module-pipe-tunnel
       args = {
         tunnel.mode = sink
         pipe.filename = "/run/zygone/speaker"
         audio.format = S16LE
         audio.rate = 48000
         audio.channels = 2
         audio.position = [ FL FR ]
         node.name = phone
         node.description = "Phone"
       }
       flags = [ ifexists nofail ]
     }
   ]
   ```

3. Start the three with the desktop, in place of PulseAudio's line:

   ```
   ExecStartPre=/bin/sh -c "pipewire & sleep 1; wireplumber & pipewire-pulse & sleep 2"
   ```

   Only one sound server may write into the pipe. Stop PulseAudio if it runs, or what both play is mixed.

4. Test it, quietly: `pw-play` with any sound file. `pactl info` says `PulseAudio (on PipeWire ...)` and
   `Default Sink: phone`.

## How loud

While the desktop is shown, its own volume is the only one. Android's media volume on the speaker is held at
its top, so the desktop's 100 % is as loud as Android goes and never louder, and the volume keys change the
desktop's volume, which it shows. When Android's screen comes back, its media volume is what it was.

- Headphones keep Android's volume as well as the desktop's, since Android's hearing limit for them is in
  the part of Android that Zygone leaves alone.
- A desktop's setting to go past 100 %, such as Plasma's "Raise maximum volume", makes the sound louder in
  the desktop and can make it crackle.
- A phone without `/dev/uinput` cannot pass its power key on to Android while it takes the volume keys. There
  they stay Android's when Android's UI is on, and the two volumes stack.

## Plasma's volume applet finds no device

The applet says "No output or input devices found" with this setup. A pipe is a virtual device to it, and it
hides those. "Show virtual devices" in the applet's menu brings the phone back. Sound plays either way.

## Where it was heard

On the Galaxy A16, S10 and M14 during `--takeover`, from PulseAudio, with a YouTube video on the A16 and
the M14. From PipeWire 1.4.2 on the Galaxy A16, under Plasma without `--takeover`: a test tone from `pw-play`,
and Plasma's volume popup and the phone's volume keys moving the `phone` output. The table is in
[Devices](DEVICES.md).

---

Previous: [Touch, mouse and keyboard](INPUT.md) | Next: [Takeover](TAKEOVER.md)

## Microphone

`/run/zygone/mic` in the guest is a pipe too, the other way round: what the phone's microphone hears comes out
of it, 48000 Hz, mono, signed 16 bit, little endian. The microphone is **off** until the guest writes a line
into its control pipe, because Android shows its microphone indicator while it is open and nobody should be
listened to without asking:

```
echo "mic on"  > /run/zygone/control
echo "mic off" > /run/zygone/control
```

With PipeWire, one more file makes an input named `phone_mic`, and WirePlumber lets programs pick it:

```
# /etc/pipewire/pipewire.conf.d/zygone-mic.conf
context.modules = [
  { name = libpipewire-module-pipe-tunnel
    args = {
      tunnel.mode = source
      pipe.filename = "/run/zygone/mic"
      audio.format = S16LE
      audio.rate = 48000
      audio.channels = 1
      audio.position = [ MONO ]
      node.name = phone_mic
      node.description = "Phone microphone"
    }
    flags = [ ifexists nofail ]
  }
]
```

Test it, with the speaker's volume low, or with headphones, so that the microphone does not hear the speaker:
`echo "mic on" > /run/zygone/control`, then `pw-record --target phone_mic /tmp/test.wav`, say something,
stop it, and `pw-play /tmp/test.wav`.

If the log (`logcat -s zygone`) says `no microphone`, Android did not give the screen process the
microphone. That process is the `system` user, not an app.

The microphone does not work in a `--takeover`. With Android's UI stopped, `audioserver` waits for services of
`system_server` that are gone, and it aborts when something records: the sound came in bursts with silence
between them (seen on a Galaxy A36, Android 17). `mic on` is refused while the panel is taken over, and says
so in `logcat -s zygone`. Use it with Android's UI up, the desktop shown on top of it.
