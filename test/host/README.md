# Host preview and fuzz test

Runs the real UI code from `src/main.cpp` on a PC, with stand-ins for Arduino, WiFi and the display.
It writes screenshots (`shot_*.ppm`) and then draws thousands of screens from random data under
AddressSanitizer, so any out-of-bounds memory access in the drawing code fails loudly.

```sh
git clone --depth 1 --branch v7.2.1 https://github.com/bblanchon/ArduinoJson.git /tmp/ArduinoJson
g++ -std=gnu++17 -g -O1 -fsanitize=address,undefined -Itest/host/stubs -I/tmp/ArduinoJson/src \
    test/host/harness.cpp -o /tmp/ui-harness
cd /tmp && ./ui-harness 3000
```
