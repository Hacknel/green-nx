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

The older `stream-log.txt` is still written during a stream. The debug report is the file to send for diagnosis.
