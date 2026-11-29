# Gemini Live voice assistant (standalone)

Firmware for the bread-compact-wifi wiring (ESP32-S3 N16R8, INMP441, MAX98357A,
SH1106 OLED) that talks directly to the Gemini Live API. No xiaozhi server and
no self-hosted server.

- Build: GitHub Actions workflow `Gemini firmware` (push to the `gemini` branch).
  Download the `gemini-firmware` artifact and flash `gemini-merged-binary.bin` at `0x0`.
- First boot opens a Wi-Fi hotspot `Gemini-Setup`; join it, open 192.168.4.1,
  pick your Wi-Fi and paste the Gemini API key. The key is stored only on the device.
- To change settings later: press the button during the first 3 seconds after power-on.
- Hands-free (set hands-free to 1 in setup): just talk; audio is streamed only while the mic level is above the threshold, and never while the speaker plays. Press the button to stop a reply.
- Push-to-talk (default): hold the talk button (GPIO47) or BOOT to speak, release to hear the answer.
- Vibration module (VCC / MOT / LED / GND, optional): VCC to 3V3, GND to GND, MOT to GPIO8,
  LED to GPIO9. MOT must go through a transistor (on the module or external); never run a bare
  motor from a GPIO. Short buzz at power-on and on button presses, one buzz when Gemini starts
  answering, three long buzzes with a reminder, two short ones on snooze/done. LED stays on
  while listening. Can be turned off in the setup page.

`lib/WebSockets` is arduinoWebSockets 2.6.1 (LGPL-2.1) with two small local patches:
`WEBSOCKETS_MAX_DATA_SIZE` can be overridden, and a weak `websocketsOnClose` hook
reports the server's close reason.
