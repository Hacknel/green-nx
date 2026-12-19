# Debug report

green-nx writes one plain-text diagnostic file on every launch:

`sdmc:/switch/green-nx/debug-report.txt`

No setting has to be turned on. The file starts when the app starts, including when a stream never begins.

## How to recover it

1. Close green-nx, or leave it on the error screen.
2. Put the SD card in a PC, or open it with a USB installer.
3. Copy `switch/green-nx/debug-report.txt`.

The previous launch is kept once as `sdmc:/switch/green-nx/debug-report-prev.txt`.

Settings shows the same path. If the card cannot be written, the app keeps running and Settings says the report could not be written.

## What it contains

Connection stages, HTTP status, sanitized service errors, ICE candidate types, and stream counters. It does not store tokens, device codes, cookies, ICE passwords, full SDP, or IP addresses.

Video counters distinguish the whole session from the current jitter-buffer generation. `packets`, `frames_rx`, `dropped`, `nacks`, and `idr_waits` stay cumulative across a jitter reset. `packets_gen`, `frames_gen`, `dropped_gen`, `nacks_gen`, and `idr_waits_gen` restart with each generation. `interval_*` is the change since the previous sample. `requested_fps` is the FPS asked of Xbox. `decode_fps` and `present_fps` are measured from decoded frames and unique presented frames. `cadence_fps` is inferred from decode spacing and is not the requested FPS.

`proc_pool_*` comes from `svcGetInfo` process memory (`InfoType_UsedMemorySize` / `InfoType_TotalMemorySize`). That pool is reserved at launch in title mode and is not the heap. `heap_used`, `heap_free`, and `heap_peak` come from newlib `mallinfo()`. `heap_region_bytes` is `InfoType_HeapRegionSize`.

`stream-log.txt` is still written during a stream, and its lines now pass through the same sanitizer. The debug report is the file to send for diagnosis.
