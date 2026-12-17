# mpstop

**`nvtop` for Apple Silicon.** A terminal monitor for the Apple GPU: live utilisation, clock, power,
temperature and unified memory, history charts, and an htop-style list of the processes using the
GPU (PyTorch `mps`, MLX, llama.cpp, Ollama, games, browsers…).

No `sudo` needed, unlike `powermetrics`-based tools.

```
 mpstop 0.1.0 │ Apple M4 │ 10-core GPU │ 24.0 GiB unified │ macOS 27.2.1                       17:49:20
  GPU[||||||||||||||||||||||||||||||||||||||||100%]  FREQ[||||||||||||||||||||||||||||||||1508/1578 MHz]
 REND[||||||||||||||||||||||||||||||||||||||||100%]   POW[||||||||||||||||||||||||||||||||||||  20.60 W]
 TILE[||||||||||||||||||||||||||||||||||||||||100%]  TEMP[||||||||||||||||||||||||||||||96°C  max 100°C]
  MEM[|||||||||||||||||||||||||||                                      1.84G used · 6.58G alloc / 24.0G]
╭─ ━ GPU % ━ MEM % ────────────────────────────────────────────────────────────────────────────── 48 s ╮
│100%                                                                  ⠈⠉⠉⠉⠉⠉⠉⠉⠉⠉⠉⠉⠉⠉⠉⠉⠉⠉⠉⠉⠉⠉⠉⠉⠉⠉⠉⠉⠉⠉⠉⠉│
│                                                                                                      │
│ 50%                                                                                                  │
│                                                                      ⠐⠒⠒⠒⠒⠒⠒⠒⠒⠒⠒⠒⠒⠒⠒⠒⠒⠒⠒⠒⠒⠒⠒⠒⠒⠒⠒⠒⠒⠒⠒⠒│
│   0                                                                                                  │
╰──────────────────────────────────────────────────────────────────────────────────────────────────────╯
     PID USER        GPU%  GPU TIME   CPU%       MEM API    COMMAND
   57882 alice       53.2      9.9s    0.4     3.20G Metal  python train.py --device mps
     606 _windowse    9.5     4h53m      -         - Metal  WindowServer
    1711 alice        0.0     6m11s    0.1      139M Metal  com.apple.WebKit.GPU
hHelp   sSort GPU%     aActive kKill   ␣Pause  +-0.25s  qQuit
```

## Install

```sh
brew install ramz-021002/tap/mpstop
```

Or from source (needs the Xcode Command Line Tools):

```sh
make
sudo make install          # or: make install PREFIX=$HOME/.local
```

Requires an Apple Silicon Mac (M1 or later) running macOS 12 or newer.

## Usage

```sh
mpstop                     # interactive view, 1 s refresh
mpstop -d 0.5              # refresh every 0.5 s
mpstop -a                  # also list processes that opened the GPU but never used it
mpstop --json -n 1         # one JSON sample, then exit
mpstop --json -d 5 >> gpu.ndjson   # log a sample every 5 s
```

| Key | Action |
| --- | --- |
| `↑` `↓` `PgUp` `PgDn` `Home` `End` | select a process |
| `s` / `F6`, `←` `→` | change sort column |
| `r` | reverse sort |
| `a` | toggle all GPU clients / only those that used the GPU |
| `k` / `F9`, `K` | send SIGTERM / SIGKILL to the selected process (asks first) |
| `space` | pause / resume |
| `+` `-` | refresh interval |
| `c` | toggle colours (`NO_COLOR` and `--no-color` also work) |
| `h` / `?` / `F1` | help |
| `q` / `F10` / `Esc` | quit |

### JSON output

`--json` prints one object per sample (newline-delimited), handy for scripts, dashboards and
Prometheus exporters:

```json
{"timestamp":"2026-12-17T12:19:20.512Z","interval_s":1.000,
 "gpu":{"model":"Apple M4","chip":"t8132","cores":10,"utilization_pct":99,"renderer_pct":99,
        "tiler_pct":99,"frequency_mhz":1556,"frequency_max_mhz":1578,"active_residency_pct":100.0,
        "power_w":22.013,"temperature_c":94.8,"temperature_max_c":97.3,
        "memory_in_use_bytes":1943863296,"memory_allocated_bytes":8375042048,
        "memory_total_bytes":25769803776,"recoveries":0},
 "processes":[{"pid":55505,"user":"alice","name":"Python","command":"python train.py",
               "api":"Metal","clients":2,"gpu_pct":67.21,"gpu_time_ns":5812345678,
               "cpu_pct":0.4,"memory_bytes":4509715456}]}
```

Fields that cannot be read are `null`.

## What the numbers mean and where they come from

| Metric | Source | Notes |
| --- | --- | --- |
| GPU / REND / TILE % | `PerformanceStatistics` of the GPU driver (IOKit) | device, renderer and tiler busy % |
| FREQ | IOReport `GPU Stats › GPU Performance States`, P-state table from `pmgr` | average clock while active / max clock |
| POW | IOReport `Energy Model › GPU Energy` | GPU power over the last interval |
| TEMP | SMC `Tg*` sensors | average of the GPU die sensors, and the hottest one |
| MEM | driver `In use` / `Alloc system memory` | unified memory the GPU has in use (green) and allocated (blue) |
| per-process GPU% | `accumulatedGPUTime` of each `AGXDeviceUserClient` | share of GPU time in the last interval |
| per-process MEM | `proc_pid_rusage` physical footprint | includes the process's GPU buffers |

Notes:

* **Temperatures run high on Apple Silicon.** 85–100 °C at full GPU load is normal; the chip
  throttles clocks (watch FREQ drop) rather than overheating. The SMC GPU sensors read about
  10 °C above the `PMU tdie` sensors that some tools show, which belong to the power-management
  chip rather than the GPU.
* **GPU memory is unified.** There is no per-process "VRAM"; MEM in the process list is the
  process footprint, which includes its Metal buffers (for PyTorch, its MPS tensors).
* **Other users' processes:** command line, CPU% and MEM are only readable when mpstop runs as
  root. GPU% works for every process either way.
* IOReport and the SMC are private interfaces. mpstop loads IOReport at run time and leaves out a
  metric it cannot read instead of failing.

## Releasing (maintainers)

The formula lives in the tap repository `ramz-021002/homebrew-tap` as `Formula/mpstop.rb`; its
template is [`packaging/homebrew/mpstop.rb`](packaging/homebrew/mpstop.rb).

1. Bump `VERSION` in the `Makefile` (and the date/version in `mpstop.1`).
2. `git tag v0.2.0 && git push origin v0.2.0`.
3. The [release workflow](.github/workflows/release.yml) builds, creates the GitHub release and
   commits the updated formula to the tap. It needs the repository secret `HOMEBREW_TAP_TOKEN`
   (a fine-grained token with *Contents: read and write* on the tap repository).

Without the token, update the tap by hand:

```sh
scripts/formula.sh v0.2.0 > ../homebrew-tap/Formula/mpstop.rb
```

## License

MIT
