# The stand-in phone

`stand_in_app.py` takes the place of a phone with Android Auto, to try and test our own receiver. It draws its own screens, codes
them to H.264 while they change, makes its own sound, and obeys the radio's touches, keys and sensors. Songs, town, contacts and
numbers are made up. It says nothing about what the genuine app would do, and works only with a receiver that was built with
`--insecure`: its certificate is made anew at each start.

## Start it by hand

It needs, with Ubuntu's names: `python3-cryptography python3-numpy libcairo2 fonts-dejavu-core ffmpeg` (an ffmpeg with libx264).
If something is missing it says so. Another ffmpeg: `--ffmpeg PROGRAM` or `AA_FFMPEG`.

1. Make the second radio with the receiver, once: "Build and run" in [ANDROID-AUTO.md](../ANDROID-AUTO.md).
2. Start the radio on a desktop, so that its window opens. The mouse is the finger:

       CMC_VM=NEW_FOLDER ./cmc-vm run

3. In a second terminal plug the phone in, and start the app at the socket that this prints:

       CMC_VM=NEW_FOLDER ./cmc-vm phone plug
       android-auto/stand_in_app.py SOCKET --log /dev/null

   The picture comes about 35 s after a start of the radio, or about 4 s after plugging in at a radio that runs.
4. Use the radio's window. The same terminal takes commands: `call`, `turn`, `message Ada hello`; `help` lists them, `quit` ends.

The car: `cmc-vm car gear D`, `car speed 50`, `car light night`, `wheel next`, `wheel voice long`, `mic FILE.wav`, `volume 20`.

## The screens

| Screen | What it does |
|---|---|
| Home | tiles, the next turn or the song, the pause button and the assistant below |
| Music | six songs. "Steady Tone" is an even 1000 Hz tone: a gap is easy to hear and to measure |
| Map | choose a place, by list or keyboard. A made-up drive with turns, a roundabout and spoken directions |
| Phone | contacts to call; answer, refuse, mute, end. A call has no sound of its own here |
| Assistant | opens the microphone, shows the level, ends when one stops talking, and says something back |
| Test | sensors, last touch and key, pictures a second, delay; day and night look, a test call, the end of the session |
| Car radio | asks for the radio's own screen |

While the car drives there is no keyboard, lists have three lines and messages are cut. Night comes from the car's light.
The made-up drive does not follow the car's gear and speed; `speed KMH` changes it.

The screens are laid out for the part of the picture that the radio shows, and as large as its dots an inch ask for. With
`--ignore-margins` the app fills the whole picture, as a phone might do that does not care: with a radio made with `--cropped` the edges are
missing then.

## Commands and scripts

    stand_in_app.py SOCKET --control C --events E.json     # C: a UNIX socket for commands, E.json: what happens, a line of JSON each
    stand_in_app.py --tell C press tile_music              # exit status 1 and the reason if it cannot be done
    stand_in_app.py SOCKET --script FILE --once            # commands from a file; exit status 1 if one fails
    stand_in_app.py --headless --script FILE               # the screens without a radio

    drive mill
    expect video_focus
    call "Test Caller"
    expect call state=answered within 20       # touch "Answer" on the radio
    shot call.png

`targets` names what can be pressed on the present screen, `state` tells song, route, call and sensors. For mistakes: `refuse
version|certificate|silence` (from the next session on), `end`, `cut`, `connect`, `pings off`, `deaf on`, `broken KIND`.
After a goodbye the phone stays plugged in, and says nothing until the radio resets it, somebody pulls the cable, or `connect` does so.
If the radio does what it may not (acknowledges what was not sent, a touch outside of the picture, a key that it did not offer, a
message on a closed channel) the log says `MISTAKE of the radio`, and there is an event `radio_mistake`; the session goes on. A message
in the clear where it must be encrypted ends it. What a genuine phone does then is not known.
`broken random 7` sends 400 messages that are nearly right, chosen by chance from the number 7, `broken fast` sound four times as fast as
it is played, `feed FILE.h264` the pictures of a file (with access unit delimiters), `feed FILE.h264 7` the same with about every
fourth one damaged. What the radio answers to that may count as its mistake.
`--leave-out calls` does not open a kind of channel. `--navigation new` sends the newer form of the messages about turns.

`../carplay/stand_in_app.py` is the same telephone over CarPlay by the OTG port: same screens and commands, `--trust` with the test
chip's certificate, and a tone as the voice of a call. It is told neither night nor driving. See [CARPLAY.md](../CARPLAY.md).

`--video FILE.h264 --sound FILE.raw --mic FILE.raw` plays files and writes down what the radio says, as before.

## What was measured

In the emulated radio on a shared, busy PC (load 10 to 15 on 2026-12-25):

| | |
|---|---|
| Touch on the radio's panel to the changed picture | half of them within 60 ms, all within 140 ms (6 for each delay, measured twice) |
| Touch in the app to the acknowledged picture, with the map moving | 2972 times: half within 37 ms, 95 % within 140 ms, the longest 0.62 s |
| Drawing and coding a picture | 3 ms and 5 ms |
| Pictures a second | 2 to 3 at rest, 20 to 23 with the moving map, mostly 30 under a moving finger, once 10 |
| Sound | 90 s of the tone out of the radio's output, under a moving finger: no gap, no jump, even level |

One and a half to two minutes after its start the radio stands still for some seconds, pictures and touches: its own speech service starts then,
see [ANDROID-AUTO.md](../ANDROID-AUTO.md).

`tests/test_stand_in_app.py` (2 minutes) tests the app with a small radio in Python, `tests/aa_radio.py`, that also has the
channels for songs, turns, calls and Bluetooth, and with the receiver's protocol part built for the PC.
