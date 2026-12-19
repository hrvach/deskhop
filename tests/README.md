# Native input regression tests

Run from the repository root on Linux with GCC, Make and CMake 3.18+:

```sh
cmake -S tests -B build/host -DCMAKE_BUILD_TYPE=Release
cmake --build build/host --parallel
cmake -E chdir build/host ctest --output-on-failure
```

The test project does not configure the RP2040 toolchain or fetch dependencies.
To run a subset, append e.g. `-R 'release|overflow'` to the CTest command.

## Coverage and boundaries

The executable compiles DeskHop sources directly, including HID parsing, hotkey
handling, report queues, the UART encoder/dispatcher and USB callbacks. It uses
the bundled TinyUSB headers, report IDs and Pico SDK FIFO implementation. The
hardware shims are confined to this target. Assertions use `CHECK` and remain
active in Release builds. Each case runs in a fresh process so that function-
static firmware state cannot leak into the next case.

- `test_keyboard.c` and `test_mouse.c`: suspend, external resume, real input,
  boot protocol, short reports, mode changes during a drag, endpoint readiness,
  failed submissions, deferred partial releases and mice with axes but no buttons.
- `test_queue.c`: full queues, partial and complete releases, ordered recovery
  and independent mouse interfaces. Under overload the final state matters;
  the tests do not assume lossless delivery of every intermediate movement.
- `test_output.c` and `test_disconnect.c`: local and forwarded input, hotkeys,
  held buttons across multiple mice, late UART packets, peer restarts during
  a drag or suspend, interface removal and output switches with or without a
  connected USB host.
- `test_uart.c`: bounded TX queue, DMA backpressure, FIFO wrap and wire bytes.
  Keeping accepted packets intact does **not** guarantee the delivery of a new
  packet submitted while TX is full.

Add a `TEST(descriptive_name) { ... }` at the beginning of a line in a
`test_*.c` file. Rebuild to register the test with CTest. `tests/mocks/devices.c`
sets up a keyboard at address 1 / instance 0 and mouse at address 2 / instance 1.
Prefer raw reports through the callbacks for integration tests and direct queue
input to isolate queue policy. No production functions are extracted as text.

The mock clock, endpoint state and DMA availability are controlled by the test.
A successful USB submission is not a physical completion. A wake request does
not imply that the host accepted it. The lock shims check re-entry but do not
model two concurrent cores, actual UART throughput or USB enumeration timing.
Forwarded events model the peer, not two simultaneously running boards.
Tests never access physical devices or write flash.
