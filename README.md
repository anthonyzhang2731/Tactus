# Tactus

**An ESP32-based swimming timing system for individual mock races and staggered starts in a shared lane.**

Tactus pairs a wireless starter with a physical finish touchpad. Choose **Mock Race** to time one swimmer and see the splits between wall contacts. Choose **Lane Intervals** to send 2–32 swimmers off one at a time in the same lane. Each swimmer gets a final time measured from their own start, and both devices display the results.

## The problem

Manual stopwatch timing requires someone to coordinate the start signal, recognize the finish, and operate the timer. For a swimmer training alone, that means finding someone to help. In a shared lane, the timekeeper also has to track who left when and which swimmer just touched the wall.

The starter gives the cues, and the touchpad records wall contacts. In Lane Intervals, swimmers keep their send-off order on every return to the pad so it can assign each touch to the right person. A separate test mode lets developers check the touchpad repeatedly without navigating the swim setup menus.

## System architecture

```mermaid
flowchart LR
    A["Mock Race<br/>Pool, distance, start delay"] --> B[Starter ESP32]
    H["Lane Intervals<br/>2–32 swimmers, 3 / 5 / 10 / 15 s apart<br/>Pool, distance, start delay"] --> B
    B --> C["DFPlayer Mini and white flash<br/>First start with marks and beep<br/>Later starts with beep only"]
    B -->|ESP-NOW setup, send-offs, abort| D[Touchpad ESP32]
    E[Physical touchpad contact] --> D
    D --> F["Touchpad TFT<br/>Race time and splits<br/>or numbered lane results"]
    D -->|ESP-NOW results and reset| B
    B --> G["Starter TFT<br/>Race time or numbered lane results"]
```

The two devices communicate directly using ESP-NOW. The implemented workflow does not require a Wi-Fi access point, a phone, or a cloud service. A third firmware project, **TEST MODE**, runs on the same touchpad hardware independently of the starter.

| Firmware | Hardware target | Responsibility |
| --- | --- | --- |
| [Starter](Starter/src/starter_main.cpp) | Starter ESP32 | Sets up both modes, runs the countdown, and cues each start with sound and a flash. Displays the race time or scrolls the lane results on both screens. |
| [Finish Touchpad](Finish%20Touchpad/src/touchpad_main.cpp) | Touchpad ESP32 | Records race time and splits in Mock Race. In Lane Intervals, assigns wall contacts in send-off order and times each swimmer from their own start. Returns the race time or swimmer list to the starter. |
| [TEST MODE](TEST%20MODE/src/test_mode_main.cpp) | Touchpad ESP32 | Standalone repeated-contact testing with a visible counter capped at 400 |

## Implemented capabilities

- **Pool and distance.** In a 25 yd or 25 m pool, choose 25, 50, 100, or 200 in the pool's units. In a 50 m pool, choose 50, 100, 200, or 400 m. Both modes offer the same courses.
- **Start cues.** After a countdown of 10, 15, 20, or 30 seconds, the DFPlayer Mini plays “Take your marks” (track 1), pauses for a random 1–3 seconds, and plays the beep (track 2). In Lane Intervals, each later swimmer gets a single beep at the selected spacing. The starter flashes white for 300 ms at every send-off.
- **Wall contacts.** The pad accepts a touch after 150 ms of continuous contact. In Lane Intervals it needs a 30 ms release between touches. Each swimmer has their own start time and their own cooldown between visits to the wall.
- **Poolside feedback.** The white lights are on when the devices are ready. The red lights blink during a swim. When the session finishes, the white lights return and the touchpad's green light comes on.
- **Session controls.** The starter can abort a swim, and the touchpad can reset both devices after a completed effort.
- **Dedicated touchpad testing.** A button starts the test. Each qualified press and release adds one to the visible count, up to 400 detections.
- **Shared display language.** Both ILI9341 TFT displays use a black background, cyan accents, and partial redraws for frequently changing values.

## Normal operating sequence

1. Power both devices. The starter opens **Swim Mode** with **Mock Race** highlighted. The touchpad shows **Touchpad Ready** and waits for the start signal.
2. On the starter, use **NAV** to move and **CONFIRM** to select. Choose **Mock Race** for one swimmer or **Lane Intervals** for a group. In Lane Intervals, select **2–32 swimmers**, then **3, 5, 10, or 15 seconds** between send-offs. Use **CANCEL** to back up if you picked the wrong mode or setting.
3. Choose the pool length, swim distance, and initial countdown. At **Ready**, press **CONFIRM** to start. Swimmer 1 leaves on the beep after “Take your marks.” Each later swimmer leaves on their own beep and flash.
4. Touch the pad on each visit to the instrumented wall and release it between swimmers. For example, a 100 m swim in a 25 m pool requires two touches per swimmer. With three swimmers, the pad expects **1, 2, 3** on the first return and **1, 2, 3** again at the finish. Passing or lapping breaks this ordering.
5. In **Mock Race**, read the final time on either screen and the splits on the touchpad. In **Lane Intervals**, once everyone finishes, both screens show **Swimmer 1**, **Swimmer 2**, and so on, each with their own elapsed time. Six results fit at once. Press the starter's **NAV** button to scroll both screens down one swimmer at a time. After the last row, the list wraps to the top.
6. Press the touchpad's external **RESET** button to return both devices to setup for the next swim.

For sensor development, flash **TEST MODE** onto the touchpad instead. Press its external reset button to start at zero, press and release the pad repeatedly, and read the counter. At 400 detections the result remains visible until a fresh button press starts another run. See the [test-mode guide](TEST%20MODE/README.md).

## Repository layout

```text
Tactus/
├── README.md
├── Tactus.code-workspace
├── Starter/                 # Independently buildable starter firmware
│   ├── platformio.ini
│   └── src/starter_main.cpp
├── Finish Touchpad/         # Independently buildable normal touchpad firmware
│   ├── platformio.ini
│   └── src/touchpad_main.cpp
├── TEST MODE/               # Alternative firmware for the touchpad board
│   ├── platformio.ini
│   ├── src/test_mode_main.cpp
│   ├── include/test_mode_state.h
│   └── test/test_counter.cpp
└── docs/
    ├── architecture.md
    ├── hardware.md
    ├── flashing.md
    └── validation.md
```

Each firmware directory is a separate PlatformIO project. Keeping all three in one repository gives the system a single version history while preserving independent builds and uploads. Generated `.pio` directories and local editor configuration are excluded from version control.

## Build and flash

Open `Tactus.code-workspace` in VS Code with the PlatformIO extension installed. Build and upload **Starter** to the starter board and **Finish Touchpad** to the pad. Those two builds include both swim modes. Select **TEST MODE** only for standalone contact testing.

From a PlatformIO terminal at the repository root:

```sh
pio run --project-dir "Starter"
pio run --project-dir "Finish Touchpad"
pio run --project-dir "TEST MODE"
```

All projects target `esp32dev` using the Arduino framework. The verified platform is Espressif32 6.13.0. Before using different ESP32 boards, configure the peer MAC addresses in the normal firmware and verify the wiring against the [hardware map](docs/hardware.md). The starter also requires DFPlayer audio media, which is not included in this repository.

See [build and flashing instructions](docs/flashing.md) for uploads and switching the touchpad between normal and test firmware.

## Engineering status

Tactus is a functional firmware under continuous hardware evaluation and use by 2 national-level swimmers. The three firmware targets have been compiled for ESP32, and the test-mode state machine has ten compile-time scenario checks covering debounce, held contacts, restart behavior, the 400-count limit, and clock rollover.

The displays show hundredths of a second. In Mock Race the touchpad starts its clock when it receives the start message. In Lane Intervals the starter reports when it commanded each beep, and the touchpad uses those offsets to calculate each swimmer's elapsed time. In both modes it timestamps a contact after validation. Measuring accuracy requires a physical comparison against a reference timer that accounts for wireless delivery, audio onset, and contact detection.

For more detail on Mock Race timing, pad placement, and the standalone sensor test, see the [architecture notes](docs/architecture.md). For software checks and planned hardware measurements, see the [validation notes](docs/validation.md).
