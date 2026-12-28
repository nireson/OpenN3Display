# Head tracking for PC games

Turn your head, and the view in your PC game or simulator turns with it. This works while the goggles show your PC screen.

**This is new.** So far it was tried with one game, on one pair of goggles. See [What was tested](#what-was-tested).

> [!IMPORTANT]
> **Press Center after you put the goggles on.** Look straight ahead and click **Center** in the app, or press `Ctrl+Alt+Home`.
> The app takes the first head position after the start as "straight ahead", and at that moment the goggles are often still on the table or in your hand. Until you press Center, the view is shifted and head tracking feels broken.

## How it works

The goggles measure how your head turns. The app reads this and passes it on to **OpenTrack**, and OpenTrack passes it on to the game.

OpenTrack is a free program for Windows, made by other people. Many games can't read the goggles directly, but they can read OpenTrack. It is not part of OpenN3Display, so you install it yourself.

Head tracking knows left and right, up and down, and tilt. It can't see you lean or move forward, because the goggles only report turns.

## What you need

- DJI Goggles N3 with firmware `01.00.0900`. PC streaming should already work ([setup guide](SETUP.md)).
- The **Settings > Analog** menu on the goggles, installed or updated with a version of the app that has the **Head tracking** switch. One file of this menu reads your head movement. Version 0.7.0 and older don't have it. Unlike streaming alone, installing the menu writes files to a protected part of the goggles (`/vendor`). [Safety & Recovery](SAFETY.md) explains the backup and the way back.
- OpenTrack on your PC.
- A game that supports head tracking.

It works with both connections, **Fast** and **Plug and play**.

## Set it up once

### 1. Install or update the menu on the goggles

Connect the goggles and open the **Analog** page.

- If you see **Install Analog**, click it and follow the steps. Don't choose **Use with this PC only**: that leaves out the menu, and head tracking needs it. You need this also if you never fly analog.
- If you see **Update now** or **Repair now**, click it and follow the steps. Restart the goggles if the app asks for it.
- If you see neither, look at the **Head tracking** switch on the **Stream** page. If the line under it says `Needs the goggles menu. Install or update it on the Analog page.`, the menu is still missing. With Analog set up for this PC only, click **Set up on goggles** on the **Analog** page.

### 2. Install OpenTrack

Download the installer (the `.exe` file) from [OpenTrack's release page](https://github.com/opentrack/opentrack/releases) and run it.

### 3. Set up OpenTrack

1. Under **Input**, choose **UDP over network**.
2. Open the settings of this input with the button next to it. The **Port** must be **4242**.
3. Under **Output**, choose **freetrack 2.0 Enhanced**. It is for games that support TrackIR. If your game needs something else, its own help or OpenTrack's pages say which output to choose.

### 4. Switch head tracking on in the app

1. Open the **Stream** page.
2. Switch on **Head tracking**.
3. **OpenTrack at** should say `127.0.0.1:4242`. That means "OpenTrack on this PC, port 4242". Leave it as it is, unless you chose another port in OpenTrack.

The app remembers these settings.

## Every time you play

1. In OpenTrack, click **Start**.
2. In the app, click **Start streaming**. After a few seconds the **Stream** page says **Head tracking** `On, 100 a second`.
3. Put the goggles on and look straight ahead.
4. **Press Center**: click **Center** in the app, or press `Ctrl+Alt+Home`.
5. Start the game.

Press Center again whenever the view is no longer straight. This can happen slowly: in our test, left/right and tilt each moved by about 1 degree in 3.5 minutes with the goggles lying still.

Head tracking stops together with the stream.

## The view turns the wrong way

Next to **Turn around:** there are three buttons. Click the one that is wrong:

| Button | Changes |
|---|---|
| **left/right** | Turning your head to the side |
| **up/down** | Looking up and down |
| **tilt** | Ear towards the shoulder |

They also work during a stream, so you can try them while the game runs.

## What the app says

You find this next to **Head tracking** on the **Stream** page while you stream.

| Text | What it means | What to do |
|---|---|---|
| `Off` | Head tracking is switched off. | Stop streaming, switch on **Head tracking**, start again. |
| `Waiting for the goggles` | The app is still connecting. This is normal for a few seconds after the start. | Wait. If it stays, open the **Logs** page: it says why. |
| `On, 100 a second` | Head movement arrives, about 100 times a second, and the app sends it to OpenTrack. | Nothing. The app can't see whether OpenTrack is listening. |
| `No data, trying again` | Head movement stopped arriving. The view in the game stays where it was. | Wait a moment, the app tries again by itself. If it stays, stop and start the stream. |
| `Used by DJI's player` | A DJI program on the goggles is using the same data. | Wait, it starts by itself when the data is free. If it stays, restart the goggles. |
| `Restart the goggles` | The goggles didn't start their part of head tracking. | Stop streaming, restart the goggles, start again. If it comes back after the restart, open the **Analog** page and click **Repair now** if it is there: with Persistent Root off, the goggles can't start head tracking after a restart. |
| `Install or update the goggles menu` | The goggles don't have the file for head tracking, or it doesn't fit this app. | Stop streaming, then [install or update the menu](#1-install-or-update-the-menu-on-the-goggles). |
| `Can't find OpenTrack's address` | The address in **OpenTrack at** can't be found. | Stop streaming and type `127.0.0.1:4242`. |

Your PC picture keeps running in all of these cases.

After a stream the app may also show the message **Restart the goggles**, with the text "The head tracking stream on the goggles didn't switch off." Then restart them. [Safety & Recovery](SAFETY.md#head-tracking) explains why.

## When it doesn't work

**The app says `On`, but the game view doesn't move.**

1. Did you click **Start** in OpenTrack? If not, look straight ahead, press Center, then click it.
2. Turn your head and look at the numbers under **Raw tracker data** in OpenTrack.
   - They don't change: check that the input is **UDP over network**, and that the port is the same in OpenTrack and in **OpenTrack at**.
   - They change: the app and OpenTrack work. Check the **Output** in OpenTrack, and that head tracking is switched on in the game. In our test with Euro Truck Simulator 2, the game's `config.cfg` had the line `uset g_trackir "1"`.

**The view is shifted or tilted.** Put the goggles on, look straight ahead and press Center. Still shifted? OpenTrack may have kept a center of its own. Keep looking straight ahead, press Center, then click **Stop** and **Start** in OpenTrack.

**`Ctrl+Alt+Home` does nothing.** Another program may be using this shortcut. The **Logs** page says so. The **Center** button still works.

**The view jumps when you look almost straight up or down.** Left/right and tilt can jump together there. That comes from the way these angles are counted and is not a fault.

**It still doesn't work.** Click **Save report** on the **Logs** page and attach the report to your [bug report](https://github.com/nitinbngowda/OpenN3Display/issues).

## Command line

`openn3display stream` has the same settings. Without an option it uses what you saved in the app.

| Option | What it does |
|---|---|
| `--headtrack`, `--no-headtrack` | Head tracking on or off |
| `--opentrack HOST:PORT` | Where OpenTrack is, for example `127.0.0.1:4242` |
| `--invert-yaw`, `--invert-pitch`, `--invert-roll` | Turn around left/right, up/down or tilt. With `--no-` in front, for example `--no-invert-yaw`, not turned around |

There is no Center on the command line. The first head position is the center, so put the goggles on before you start, or use the app.

The command line doesn't tell you if the goggles didn't switch their part off after a stream. Only the app's window looks for that. How to look yourself: [Safety & Recovery](SAFETY.md#head-tracking).

## Remove it

**Uninstall** on the **Device** page removes the file for head tracking together with the menu. Use the version of the app that installed it, or a newer one. Version 0.7.0 doesn't know this file and leaves it on the goggles.

## What was tested

On one pair of Goggles N3 with firmware `01.00.0900`, on 2026-12-28:

- **Fast**, 5 minutes: 100 head positions a second, none missing. The video ran as well as without head tracking. The PC showed a mostly quiet picture then, not a game.
- **Plug and play**, 1 minute: none missing.
- OpenTrack 2026.1.0 with the demo of Euro Truck Simulator 2, over **Fast**: the view in the truck followed the head, Center worked from inside the game, and **left/right** could be turned around while the game was running.
- Left/right, up/down and tilt went the correct way round in OpenTrack.
- The goggles switched their part off again each time: after Stop, after the app was killed, after the cable was pulled, and when Analog was started.

**Not tested yet:**

- Other games, and tilt inside a game. Some games ignore tilt.
- The buttons **up/down** and **tilt** with real goggles. Only **left/right** was tried in a game.
- How long the picture takes to follow your head. We have not measured it.
- Long sessions. The longest counted run with the app was 5 minutes.
- Whether the video drops pictures while a game runs. We did not count them there.
- The cable pulled and put back within 10 seconds.
- A linked drone, or streaming straight after an O4 flight.
- Other firmware, and a second pair of Goggles N3.
