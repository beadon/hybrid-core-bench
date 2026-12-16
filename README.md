# hybrid-core-bench

How much is one more CPU-bound thread worth on a P-core, on an E-core, or on the second hardware thread of a busy core? And what does that work do to threads with deadlines, such as audio and video calls?

This small benchmark answers both for your machine. It was written for [Firefox bug 2105738](https://bugzilla.mozilla.org/show_bug.cgi?id=2105738), about reporting physical core counts. The author has no CPU with E-cores, so **results from hybrid CPUs are very welcome**: Intel 12th generation Core and later, especially laptops.

## What it does

1. Reads the CPU topology from the operating system.
2. Compresses generated text with zlib, with threads pinned to chosen cores, and reports MB/s.
3. Runs 8 threads that wake every 1 ms and compute for 0.3 ms, while other threads compress, and reports how many deadlines they miss.

It takes about 3 to 4 minutes and prints Markdown. It opens none of your files, writes none, and does not use the network. The report names your CPU model, OS version and core layout, and nothing else about you. No administrator rights are needed.

The whole program is `corebench.cpp`. The `zlib` folder is Firefox's copy of zlib.

## Build and run

**Linux** (needs CMake and a C++17 compiler):

```sh
cmake -B build && cmake --build build
./build/corebench
```

**Windows 10 version 1803 or later** (needs CMake and Visual Studio with C++), from a Developer Command Prompt:

```bat
cmake -B build
cmake --build build --config Release
build\Release\corebench.exe
```

macOS is not supported, because it has no way to pin a thread to a core.

## For a useful result

- Use mains power on a laptop.
- Close other programs, and wait a few minutes after starting or waking the machine.
- If the report ends with a warning that the machine was busy, please run it again.

`--topology` prints the core layout only. `--quick` takes about 20 seconds, for checking that it works. `--level 9` uses zlib's highest level.

## Share your result

Open an issue here and paste the output, or add it to the bug. Please mention if it is a laptop.

## Limits

- The deadline test is a stand-in. It uses ordinary threads at normal priority, where a browser may give its audio threads a higher one.
- Clock speed is not recorded, so a slower result with more threads includes any drop in clock speed.
- On Linux, E-cores are recognised on Intel hybrids only. On Windows, the classes are Windows' own `EfficiencyClass`.

## License

`corebench.cpp` is under the Mozilla Public License 2.0. zlib has its own license, in `zlib/LICENSE`.
