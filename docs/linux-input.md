# MiSTerCast Linux input forwarding

Enable **Joysticks: Digital** or **Analog** and **PS2: Keyboard** or **Keyboard & Mouse** in the Groovy OSD before streaming. In MiSTerCast's **Connection** panel, select the Linux gamepads, keyboard & mouse independently. **Active Linux gamepads** selects Controller 1, Controller 2 or Both. Mouse sensitivity is 100% by default. Other values scale relative X/Y with fractional counts carried between packets. The Linux desktop still applies its pointer acceleration settings.

A stream started with a native input mode registers once before video initialization. Its native modes can be toggled during the stream. Start a new stream to add native forwarding when the current stream started without it. Direct mpv control can share the connection with the keyboard & mouse. The mpv controls and Linux gamepads are mutually exclusive to avoid duplicate playback actions. Existing `systemGamepads`, `gamepadSlots`, `controllerEnabled` & `mpvIpcPath` settings retain their values and meanings.

## Install on Arch Linux or CachyOS

The packaged udev rule limits `/dev/uinput` to the `mistercast-input` group. Membership permits local input injection. Add only the account running MiSTerCast. On a source installation, install the rule from `packaging/`. The Arch package installs it under `/usr/lib/udev/rules.d/`.

```sh
sudo pacman -S --needed base-devel cmake ninja qt6-base pipewire lz4 lcms2
sudo groupadd -f mistercast-input
sudo usermod -aG mistercast-input "$USER"
sudo install -m 0644 packaging/70-mistercast-input.rules /etc/udev/rules.d/70-mistercast-input.rules
sudo modprobe uinput
sudo udevadm control --reload-rules
sudo udevadm trigger --subsystem-match=misc --sysname-match=uinput
```

Log out & back in after changing group membership. Run MiSTerCast from your KDE Wayland session as your regular user. The UDP input protocol validates the registered peer IP and source port and provides no cryptographic authentication. Enable desktop input on a trusted network.

## Groovy compatibility

Build & install the HPS program from `asdgdg355235/Groovy_MiSTer` branch `feature/analog-triggers` with the PS/2 update. The change is in the HPS program. It works with the branch's existing compatible FPGA core. See [Groovy build instructions](https://github.com/asdgdg355235/Groovy_MiSTer/blob/feature/analog-triggers/docs/controller-mapping.md).

| Packet length | Contents |
| --- | --- |
| 9 / 17 / 21 | Both controller snapshots, with optional sticks and proportional triggers |
| 37 | Four-byte little-endian frame, one-byte order, 32 keyboard bytes |
| 41 | The 37-byte keyboard snapshot plus PS/2 status, X, Y & Z |

Native forwarding uses the existing five-byte `GMTR\x01` registration on UDP 32101. Mpv-only streams retain the original one-byte registration. The updated sender reserves scancode 255 in 37/41-byte packets for opted-in clients. It identifies corrected sequencing, one-shot mouse deltas & a keepalive every 120 idle blits. Keyboard changes and keepalives carry mouse buttons with zero relative data. Two identical movements with different sequence numbers both reach Linux. Lost relative movement is lost. Each newer snapshot can restore button & keyboard state.

The receiver converts the SDL scancode bitmap to evdev keys. Both sides support the standard modifiers, function & keypad keys plus mute and volume. SDL scancodes above 255, including playback and track-selection codes, are outside this bitmap. The sender clips mouse axis overflow to ±255 and transmits the sign in the status byte. The receiver inverts PS/2 Y, sign-extends the wheel byte and publishes only the three buttons carried by this protocol. The old sender still supplies keyboard state & mouse buttons. Its mouse deltas are ambiguous and are ignored until the HPS update is installed. Legacy keyboard packets also retain any aliases and missing keys in their sender's old scancode table.

The input worker rejects duplicate and out-of-order snapshots on separate controller and PS/2 sequences. Its controller and legacy PS/2 timeout is `max(60 s, 2700 / cadenceHz + 15 s)`. The corrected PS/2 timeout is `240 / cadenceHz + 1 s`, or 5 seconds at 60 blits/s, allowing one lost keepalive. The next accepted snapshot restores held state. On expiry, disable or stop, the affected devices release held controls and close. The updated HPS sender clears disconnected device state and releases existing holds when MiSTer rebuilds its input table on hotplug. A key held through that rescan may need a fresh press. Check the status log for registration, first snapshots, device creation, errors, timeouts & packet counts.

## Controller bindings

| Wire control | Canonical name | evdev | Xbox-style label |
| --- | --- | --- | --- |
| B1 | South | `BTN_SOUTH` | A |
| B2 | East | `BTN_EAST` | B |
| B3 | West | `BTN_WEST` | X |
| B4 | North | `BTN_NORTH` | Y |
| B5 | Select | `BTN_SELECT` | Back/View |
| B6 | Start | `BTN_START` | Start/Menu |
| B7 | LeftShoulder | `BTN_TL` | LB |
| B8 | RightShoulder | `BTN_TR` | RB |
| B9 | LeftTriggerDigital | `BTN_TL2` | LT |
| B10 | RightTriggerDigital | `BTN_TR2` | RT |
| L3 / R3 | LeftStickClick / RightStickClick | `BTN_THUMBL` / `BTN_THUMBR` | L3 / R3 |
| Right/Left, Down/Up | DPadX / DPadY | `ABS_HAT0X` / `ABS_HAT0Y` | D-pad |
| LX / LY | LeftStickX / LeftStickY | `ABS_X` / `ABS_Y` | LS |
| RX / RY | RightStickX / RightStickY | `ABS_RX` / `ABS_RY` | RS |
| L2 / R2 travel | LeftTrigger / RightTrigger | `ABS_Z` / `ABS_RZ` | LT / RT |

Sticks use −128 to 127, with center zero. Trigger travel uses 0 to 255 and returns to zero on release. Digital trigger events remain available. Wire positions, existing evdev codes, names, IDs & udev gamepad links are preserved. The Groovy OSD auto-mapping and a saved per-core MiSTer assignment can choose different physical buttons for B5–B10. Keep the saved assignment if it already works or change the MiSTer core assignment to match the table. The Linux mapping does not rewrite saved configs.

## SDL, Steam Input & Wine

The Linux fallback in SDL can map West/North through the Xbox-style kernel aliases `BTN_X` and `BTN_Y`, which have the opposite physical positions. In Digital mode some SDL builds can also assign the trigger axes to the absent right stick. Generate the override from MiSTerCast's actual names and evdev table, then pass it to the consuming SDL application.

```sh
SDL_GAMECONTROLLERCONFIG="$(mistercast --sdl-mappings analog)" your-sdl-game
SDL_GAMECONTROLLERCONFIG="$(mistercast --sdl-mappings digital)" your-sdl-game
```

Use the one line that matches the Groovy OSD mode. The stable GUIDs are `06007c074d6953546572436173742000` for Controller 1 and `06003c064d6953546572436173742000` for Controller 2. The two modes share those GUIDs and differ in the available axes, so load only the matching mapping. Steam Input has its own layout controls. If Steam's controller test shows a different layout or Wine/Proton reports a second controller through Steam Input, check the active Steam Input layout and test with one controller backend enabled. In RetroArch, test automatic recognition before changing an existing per-device binding. Start applications that lack hotplug support after the virtual devices appear.

## Verification

```sh
cmake -S . -B build-release -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON
cmake --build build-release -j
ctest --test-dir build-release --output-on-failure
cmake -S . -B build-debug -DCMAKE_BUILD_TYPE=Debug -DBUILD_TESTING=ON
cmake --build build-debug -j
ctest --test-dir build-debug --output-on-failure

./build-release/virtual_gamepad_test
./build-release/real_gamepad_test --sdl-mapping-only
./build-release/real_gamepad_test
evtest /dev/input/by-id/mistercast-keyboard-event-kbd
evtest /dev/input/by-id/mistercast-mouse-event-mouse
evtest /dev/input/by-id/mistercast-gamepad-1-event-joystick
evtest /dev/input/by-id/mistercast-gamepad-2-event-joystick
```

The mixed-input harness prints median, p95 & p99 for real loopback UDP reception to mocked `uinput` write entry. It excludes the network hop, the kernel event consumer and display latency. The real gamepad test exercises evdev & installed SDL runtimes and returns skip code 77 when the host cannot open `/dev/uinput`. Use evtest during a MiSTer stream to exercise left/right modifiers, negative motion, two identical consecutive moves, wheel directions, both trigger releases, physical hotplug, live disable and stream shutdown. Verify typing and pointer behavior under KDE Wayland and both pad layouts in the consuming applications.

## Reference basis

- `psakhis/Groovy_MiSTer` `109908c9`, `hps_linux/src/support/groovy/groovy.cpp` (`groovy_send_ps2`, `groovy_send_keyboard`, `groovy_send_mouse`, `setBlit`, `sendACK`) and `api/groovymister.h` (`fpgaPS2Inputs`, `GM_JOY_*`) define the packet shape and input timing. `hps_linux/src/user_io.cpp` (`user_io_mouse`) defines overflow, Y polarity & wheel encoding.
- `s3gfaultx/mistercast-linux` `bcb6988`, `src/stream/StreamController.cpp` (`start`, `stop`) defines stream ownership and queued Qt status delivery. `iequalshane/MiSTerCast` `b7493f9`, `Library/MiSTerCastLib/groovymister.cpp` (`PollInputs`, `setFpgaPS2Inputs`) confirms the wire lengths, offsets and little-endian sequence fields.
- [Linux Gamepad Specification](https://docs.kernel.org/input/gamepad.html) defines positional buttons and stick/hat naming. MiSTerCast preserves the branch's existing `ABS_Z`/`ABS_RZ` trigger convention. SDL2 and SDL3 Linux `SDL_sysjoystick.c` (`ConfigJoystick`, `LINUX_JoystickGetGamepadMapping`) determine the joystick axis ordering and fallback assignments.
