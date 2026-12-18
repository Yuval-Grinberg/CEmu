# CEmu headless control protocol

`cemu-headless` runs the emulator core without Qt and accepts line-oriented
commands on standard input. Each command produces exactly one `OK` or `ERR`
response on standard output. Core diagnostics are written to standard error.

Build from the repository root with:

```sh
make -C tests/autotester -j4 cemu-headless
```

For core debugging and calculator software-console output (for example,
CEdev's `dbg_printf`), initialize the `core/debug/zdis` submodule and build with:

```sh
git submodule update --init core/debug/zdis
make -C tests/autotester -j4 cemu-headless DEBUG_SUPPORT=1
```

The Makefile builds the core library automatically. `DEBUG_SUPPORT` defaults
to `0` and also applies to the `autotester` target. It controls emulator debugger
features; optimization and compiler debug symbols still follow `CFLAGS` and
`CXXFLAGS`. The headless runner enables software debug commands and sends their
console output to standard error, preserving the control protocol on standard
output.

Clean both the core and frontend before changing `DEBUG_SUPPORT`:

```sh
make -C core clean
make -C tests/autotester clean
```

Start it with either a ROM or a saved CEmu image.

With `DEBUG_SUPPORT=1`, add `--ez80-gdb-port 1234` to start the
[eZ80 GDB server](../../docs/gdb-remote.md) on `127.0.0.1`. The port must
be available and in the range 1 to 65535. The server processes requests
during emulation, for example while `run-realtime 60000` is running.

You can also pass the python models' SAMD21 flash image:

```sh
./cemu-headless --image state.ce --arm-rom samd21-flash.bin
```

The process prints `CEMU_HEADLESS_READY` when it is ready for commands.

Supported commands:

- `run <ms>` advances the emulator by the requested emulated milliseconds.
- `run-realtime <ms>` advances in one-millisecond steps paced against the host
  clock, allowing asynchronous physical USB reset and hotplug work to settle.
- `key <name> [hold-ms]` presses and releases one calculator key.
- `keys <sequence>` runs the same comma-separated key syntax as the autotester.
- `launch-asm <program-name>` queues `Asm(prgmNAME` through the OS keycode
  interface, starting from the home screen. Requires an OS that permits ASM
  execution and a program name of 1-8 uppercase letters/digits, starting with a
  letter. Advance emulation with `run` to execute the queued Enter key.
- `screenshot <path>` writes the current 320x240 LCD as a 24-bit BMP.
- `screen-hash` returns an FNV-1a hash of the RGBA8888 LCD frame.
- `save-state <path>` writes a CEmu `.ce` state.
- `send-file [ram|archive|auto] <path>` transfers a calculator file. The
  destination defaults to `auto`.
- `receive-file <name> <path>` writes the calculator variable `name` (its VAT
  name, for example the AppVar `UTLOG`) to `path` as a TI file, the reverse of
  `send-file`. Replies `ERR variable not found` when there is none.
- `usb <VID:PID|bus#address|disconnect>` attaches a physical USB device to the
  emulated host controller, or disconnects the current USB peer.
- `usb <backend> [args...]` plugs one of the emulated peers instead:
  `usb bridge HOST:PORT [args...]` (an external peer over TCP, see
  `core/usb/bridge.md`), `usb msd IMAGE` (mass storage on a disk image),
  `usb dusb send:FILE...` (a computer sending variables) or
  `usb physical VID:PID`.
- `mark <token>` writes `[mark <token>]` to standard error, then replies. All
  console output produced before the command (for example the calculator's
  `dbg_printf`) comes before the mark, so a client that reads standard error
  up to the mark has seen every line up to that point in emulated time. The
  reply, `OK mark <token> cycles=<n>`, gives the CPU cycle count since power-on
  (the same count as `stats`), so the client can tell when in emulated time
  those lines were written.
- `usb-status` reports the USB controller's OTG control/status, port
  status/control, USB command and status, device address and frame index
  registers in hex.
- `reset` resets the emulated calculator.
- `status` reports the device, ASIC revision, Python flag, and run rate.
- `peek <hex-address> [count]` returns `count` bytes (1 to 4096, default 1) read
  from the address space without side effects, as hex: `OK peek 3F00C9`.
- `poke <hex-address> <hex-bytes>` writes bytes through the debugger memory map
  (flash included, ignoring its protection), for example `poke D0008E 01`.
  An unmapped address rejects the whole command before any writes. Mapped I/O
  still follows each register's write behavior.
- `keydown <name>` and `keyup <name>` press and release a key separately, without
  running the emulator, to inspect the calculator while a key is held.
- `regs` reports the CPU registers (PC, SPL, AF, BC, DE, HL, IX, IY), ADL and
  whether the CPU is halted. With a stack of IX frames, the caller's IX is at
  (IX) and the return address at (IX+3): enough to see where a program hangs.
- `stats` reports the cycle counters since power-on: total and halted cycles,
  cycles taken by the LCD's DMA, flash accesses (`flash-accesses`, including
  reads and writes), serial flash cache misses (revision M and later: an 8 KB
  cache, about 197 cycles per miss), and the flash wait cycles.
- `lcd-dma <0|1>` emulates the LCD's DMA, which takes RAM cycles from the CPU
  while the screen refreshes (off by default here), or turns it off.
- `line-profile on` counts, for each 32-byte line of flash, how many times the
  CPU entered it through the serial flash cache (first touch after a flush or
  after touching another line) and how many of those missed the cache. Reads
  and writes can both touch the cache. `line-profile save <path>` writes the counters
  (2 per line: entries then misses, 32-bit, host byte order, 524288 lines for
  the 16 MB address space); `line-profile off` stops counting.
- `line-trace on <path>` writes every line entered, in order, as 32-bit line
  numbers (address / 32, host byte order), for cache simulations and code layout
  studies. Starting a new trace closes the previous file before opening the new
  one, which replaces any existing contents at that path. `line-trace off`
  closes the file. Starting or stopping a trace reports an error if the previous
  trace could not be written. The process also exits with an error if it cannot
  finish an active trace at shutdown.
- `pc-profile on <hex-lo> <hex-hi>` counts, for each address in [lo, hi), the
  CPU cycles spent in instructions that start there: the non-halted cycles from
  the start of an instruction to the start of the next, so memory wait states,
  LCD DMA stalls and the cost of entering an interrupt are included. Halted
  cycles are not. Unlike `line-profile`, it works for code anywhere, including
  RAM (for example libraries that LibLoad relocated). `pc-profile save <path>`
  writes one 32-bit counter per address (host byte order); `pc-profile off`
  stops counting. Turning it on again starts from zero.
- `pc-trace on [count]` keeps the start addresses of the last `count`
  instructions executed (a power of two, 65536 by default) in a ring buffer.
  `pc-trace save <path>` writes them oldest first as 32-bit addresses (host
  byte order) and reports how many; `pc-trace off` frees the buffer. Use it to
  see the path that led to a crash or hang.
- `flash-cycles <n>` makes every serial flash read cost n cycles without the
  cache; 10 is close to a calculator made before revision M (parallel flash with
  the OS's 9 wait states), to compare a program's speed on older hardware with a
  revision M ROM. `stats` still counts those reads and reports their delay
  relative to a two-cycle serial flash access. Fixed timing requires line
  profiling and tracing to be off. `flash-cycles 0` restores cached timing
  and allows profiling and tracing again.
- `help` lists commands.
- `quit` exits cleanly.

With `-DDEBUG_CONSOLE_SUPPORT` (for example, `make CPPFLAGS=-DDEBUG_CONSOLE_SUPPORT`
in `core/`), output from the calculator's debug console (including the toolchain's
`dbg_printf`) is written to standard error. With `-DDEBUG_SUPPORT` alone, debug
console output requires the debugger's software commands setting.

For example:

```text
run 2000
key down
key enter
run 5000
screenshot /tmp/python.bmp
quit
```
