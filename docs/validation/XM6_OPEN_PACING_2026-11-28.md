# Investigating XM6 channel-open failures and late audio packets

On November 7 a 600-second, 48 kHz trial at fixed 990 kbps stopped after reading 93.3867 seconds of source audio. The player was already 40,566 µs late when it first checked the rejected packet. The longest media write anywhere in that run took 28,900 µs. The old report could not identify which write preceded the miss. In a separate power-cycle test, Windows returned error 71 on two attempts to open the channel and neither attempt sent media. These observations prompted two independent measurements. [November 7 trial record](XM6_SUSTAINED_2026-11-07.md)

The software results below cover [driver and player revision 54e6771](https://github.com/peianchen/open-ldac-windows/commit/54e6771855db5226602346615ec22f843a797b3e). For observations from the physical test and its disposition, use the [November 28 case record](xm6-open-pacing-2026-11-28.json).

## Physical results

The original guest pairing produced three isolated channel-open failures before the first media packet. Each had Win32 error 31, lower status `0xC0000001`, and a guest `BTHUSB` event 16 for this headset. Powering the headphones off and on did not clear the symptom. After a new guest pairing and stock Audio Sink enumeration, the same signed driver and player opened both channels and sent media. A separate, clean snapshot preserves this pairing. The original snapshot was retained.

With a 48 kHz test signal at 660 kbps the listener heard the signal and reported switching the headset off and on while it was audible. The worker had read 21.296 seconds of source audio, recorded a pacing timeout and made zero restarts. A fresh worker subsequently opened both channels without a separate service-discovery query and read 16.888 seconds at 660 kbps before another pacing timeout. The trial requesting 330→990 stopped before the control was sent. The earlier three 60-second manual bitrate trials remain documented in the November 7 report.

The 600-second trial with a 60-second idle period and no progress polling lost guest control. The controller timed out and its result export failed. A cold boot recovered the initial WAV inspection and four baseline probe files. Sender counters and final status could not be recovered. The listener reported bilateral sound during part of the window. Its origin and duration cannot be attributed to this worker. An earlier music preflight also stopped at a WMI query. The subsequent music runs checked the driver through Windows Service Control Manager and verified its file hash before starting playback.

For the piano excerpt the sender selected 990 kbps with the original 96 kHz input. It wrote 3,546 packets on the first run and 838 on replay. On the first run the listener recognized the piano in both ears. The two runs read 18.917 and 4.475 seconds of source audio before a timer-wake check reported lateness of 327.298 and 178.381 ms, respectively. Neither completed the 30-second file. The preceding write on the first run took 0.868 ms. The observed lateness includes the time the playback thread waited to run again. The specific scheduler or timer cause remains unknown.

The host was on AC. CPU time and peak working set were collected where available. Electrical power, battery runtime and acoustic fidelity were not measured. The production audio endpoint and daily-host installation remain pending.

| Trial in order | Initial / final kbps | Source read (s) | Media packets | Win32 | Peak lateness (ms) | Restarts |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Original pairing, first OPEN | 990 / 0 | 0.000 | 0 | 31 | 0.000 | 0 |
| Original pairing, independent OPEN | 990 / 0 | 0.000 | 0 | 31 | 0.000 | 0 |
| Original pairing, after idle power cycle | 990 / 0 | 0.000 | 0 | 31 | 0.000 | 0 |
| New pairing, first 990 trial | 990 / 990 | 0.336 | 62 | 1460 | 149.740 | 0 |
| New pairing, lighter monitoring | 990 / 990 | 0.405 | 75 | 1460 | 46.937 | 0 |
| 660, user power cycle | 660 / 660 | 21.296 | 2,661 | 1460 | 43.920 | 0 |
| 660, fresh worker after power cycle | 660 / 660 | 16.888 | 2,110 | 1460 | 44.475 | 0 |
| 330, planned manual change to 990 | 330 / 330 | 1.264 | 78 | 1460 | 44.738 | 0 |
| Quiet trial, guest stopped responding | 990 / — | — | — | — | — | — |
| Piano, WMI preflight stopped | 990 / — | — | — | — | — | — |
| Piano, first transmission | 990 / 990 | 18.917 | 3,546 | 1460 | 327.298 | 0 |
| Piano, independent replay | 990 / 990 | 4.475 | 838 | 1460 | 178.381 | 0 |

Source read is the final attempt’s read count divided by the WAV sample rate. Zero actual kbps means the first OPEN failed before negotiation. Dashes indicate unavailable measurements. Media packets count successful writes on the sender. The listener’s observations are recorded separately above.

After evidence export, the physical radio returned to its three original host bindings and the VM shut down on the new clean pairing snapshot. Secure Boot was enabled. The clean runtime had zero project drivers, services, Driver Store packages or test certificates. The preserved fault checkpoint occupies approximately 7.08 GB of additional disk and saved memory. The guest-only test driver was never installed on the laptop host.

## Reproduce a channel-open observation

Use an elevated shell in the test VM with the matching transport loaded, its target interface identified, and the player and probe in the current directory. Reserve that interface for one player. A probe opens a Windows device handle even for a diagnostic query. Collect the two pairs of snapshots while the player is stopped and pending operations have settled. Preserve partial or failed runs in their own directories.

This foreground example takes one 48 kHz stereo WAV and fixes the bitrate at 990 kbps. Set the interface index and WAV path to match the guest. A service-based experiment uses the same two snapshot pairs around its worker.

```powershell
$index = 0
$wav = 'C:\Lab\signal-48k.wav'
$case = New-Item -ItemType Directory -Path ('case-' + (Get-Date -Format yyyyMMdd-HHmmssfff))

function Save-Probe([string]$mode, [string]$name) {
    $lines = & .\wldac_probe.exe $mode $index
    if ($LASTEXITCODE -ne 0) { throw "Probe failed for $name" }
    $lines | Set-Content -LiteralPath (Join-Path $case.FullName "$name.json") -Encoding utf8
}

Save-Probe '--diagnostics' 'before-diagnostics'
Save-Probe '--open-diagnostics' 'before-open-diagnostics'
& .\wldac_player.exe --play $wav --connect --device-index $index --bitrate 990 --reconnect-restart 0 --result (Join-Path $case.FullName 'playback.json')
$playerExit = $LASTEXITCODE
Save-Probe '--diagnostics' 'final-diagnostics'
Save-Probe '--open-diagnostics' 'final-open-diagnostics'
"Player exit code = $playerExit"
```

Capture the final pair even if the player reports a connection failure. Keep all five JSON files together. On a computer with the checkout and Python, run the following from the repository root with the saved case directory.

```text
python tools/summarize_open_attempt.py <case-directory>
```

The legacy query, `--diagnostics`, counts all OPEN sends, completions and failures on the loaded device. The new `--open-diagnostics` query returns the sequence number, lower Windows Bluetooth stack completion status and any recognized L2CAP rejection code for the most recent OPEN completion.

| Summary result | Interpretation |
| --- | --- |
| `single_failed_open_in_window` | One send, one completion and one failure occurred. The detailed sequence matched the cumulative completion count at both ends. In this isolated window the lower status belongs to the failed attempt. |
| `no_unique_failed_open` | The snapshots do not isolate one failed OPEN. This also covers a successful session with multiple channel opens. Read the playback report for that session. |
| `detail_unavailable` | An archived case has both legacy snapshots and the playback report, but neither detailed snapshot. The lower status and rejection reason are unknown. |

Treat a missing half-pair, decreasing counters, or a contradictory status/rejection pair as an invalid capture. When the lower status is `0xC00000D0` (`STATUS_REQUEST_NOT_ACCEPTED`), the reported L2CAP response can distinguish unsupported PSM (2), security block (3) or unavailable resources (4). A null response means the driver observed no recognized rejection code. Win32 error 71 alone does not identify one. [Probe](../../tools/native_probe.c) · [OPEN completion handling](../../driver/transport/client.c) · [Attribution rules](../../tools/summarize_open_attempt.py)

### If the lower status is generic

An OPEN can finish with `0xC0000001` and no L2CAP rejection code even when Windows records a more specific symptom in the guest System log. In this trial the guest Bluetooth USB driver logged event 16 for the XM6 address during each of the first three attempts. The message reported a mutual authentication failure. The first two attempts preceded an idle power cycle and the third followed it. A fresh Audio Sink service query succeeded on both sides of that cycle. Service discovery alone was therefore insufficient to predict whether the media session would open.

To repeat the check, record the worker start and end times in UTC. Read the guest System log with `Get-WinEvent` restricted to that interval and provider `BTHUSB`. Match the address against the test headset locally before assigning an event to it. Publish the provider, event ID, count and relative timing. Keep the raw messages containing the address in the private results directory. These observations identify an authentication failure in that interval. They do not identify which side retained an outdated pairing key.

## Interpret a pacing failure

In `playback.json`, verify `timing.available`, `timing.last_timeout_source` and the I/O timeout counts. The player rejects an audio packet when its owner thread observes lateness greater than 40 ms. The new `timing.last_miss` record describes the most recent rejection. A zero `sample_rate` means no miss was recorded. Divide `timing.last_pacing_miss_offset` by `last_miss.sample_rate` to locate the rejected packet in seconds of source audio within that playback attempt.

| Field in `timing.last_miss` | Observation |
| --- | --- |
| `lateness_us`, `after_timer_wake` | Distance past the packet deadline and whether the owner had already returned from its timer wait. |
| `first_check_to_miss_us` | Time between the first deadline check for this packet and the rejection. Zero is expected when the first check rejects it. |
| `previous_offset`, `previous_lateness_us` | Source-frame offset and release lateness of the immediately preceding successfully written packet. Use these and the three intervals below only when `previous_packet_valid` is true. A pause or channel close breaks the link. |
| `release_to_write_us` | Time from the previous packet's pacing release to the start of its media write. |
| `write_us` | Elapsed time of that particular write. Compare it with `max_media_write_us`, the maximum across the adapter's lifetime. |
| `completion_to_first_check_us` | Time from the previous write's observed completion to the missed packet's first deadline check. This interval can contain input, encoding, control handling and time descheduled. |

The player reuses timestamps from the Windows performance counter and retains a fixed-size record. The change adds no packet log, wakeup or busy-wait. The 40 ms limit, manual bitrate selection and reconnect rules are unchanged. The intervals locate elapsed time on the guest playback thread. Distinguishing CPU execution from scheduler delay needs a separate trace. Measuring audibility, radio delivery and battery power requires separate observations. [Timing implementation](../../src/win_native_io.c)

## Software verification on November 28

| Fixture | Observed result | Scope |
| --- | --- | --- |
| Native adapter with simulated lower driver | 10,567 checks passed | Covers known negative responses, missing/invalid responses and completion sequencing. |
| Windows named pipe owned by the test | 1,581 checks passed | Includes a deliberate 100 ms pause between a successful write and the next packet's first check, plus an after-wake timing calculation with fixed timestamps. |
| Windows player command line | 92 checks passed | Exercises player options and the no-miss report defaults without opening a radio channel. |
| Saved-report interpreter | Seven local unit tests passed | Includes shifted windows, inconsistent completion status, unknown response codes, partial snapshots and legacy captures. Run `python -B tests/open_evidence.py` to reproduce on the current checkout. |

The Windows player built with Zig 0.14.1 and `-O2 -Wall -Wextra -Werror`. Its SHA-256 was `150d43fc8082b81726d6425970acb30ae47c76d10680dbf22fe997420b67ec1b`. Three GitHub Actions runs completed successfully for `54e6771`. The seven-test report interpreter was subsequently verified on Windows and Linux at `b812456`. [Report interpreter CI](https://github.com/peianchen/open-ldac-windows/actions/runs/46044006224)

- Windows and Linux offline codec/protocol tests and Linux lifecycle sanitizer checks. [Offline workflow](https://github.com/peianchen/open-ldac-windows/actions/runs/46043387832)
- Unsigned x64 transport build with WDK code analysis, INF validation and package manifest. [Native transport workflow](https://github.com/peianchen/open-ldac-windows/actions/runs/46043387816)
- Unsigned synthetic-provider kernel lab build with WDK code analysis. Runtime Driver Verifier requires a separate VM run. [Kernel lab build workflow](https://github.com/peianchen/open-ldac-windows/actions/runs/46043387900)

## Preparing the 30-second piano excerpt

Kimiko Ishizaka plays the Aria from Johann Sebastian Bach's *Goldberg Variations*, BWV 988. The Open Goldberg Variations project released this performance in 2012 under the CC0 1.0 public domain dedication. The linked FLAC preserves the stereo recording at 96 kHz and 24 bits. The original and the excerpt are kept outside this repository. [Recording credits](https://commons.wikimedia.org/wiki/File:Goldberg_Variations_BWV_988_01_Aria.flac) · [Original FLAC](https://upload.wikimedia.org/wikipedia/commons/7/7d/Goldberg_Variations_BWV_988_01_Aria.flac) · [CC0 dedication](https://creativecommons.org/publicdomain/zero/1.0/)

1. Verify the original FLAC's SHA-256, `9f09f3add96b887b890d896c188b336db0aad30a3c7820de8913f1ce2aaf644d`. Decode to stereo samples at the native rate. Keep zero-based frames 164,792 through 3,044,791 inclusive, about 1.716583 to 31.716583 seconds. This places the first piano notes near the start.
2. Apply the same linear ramps to both channels, from zero to one over the first 1,440 frames (15 ms) and from one to zero over the last 7,680 frames (80 ms), including both endpoints. Apply a single gain of 0.20775574141037212 to both channels for a sample peak of −24.0 dBFS. On samples normalized to full scale, multiply by 8,388,608, round to nearest integer (ties to even), and write a plain RIFF WAV as little-endian signed PCM24.
3. Verify 2,880,000 stereo frames (30.000 s) and WAV SHA-256 `726cf56b730e4315d696c6cea9a0727adfd913c569b6673008b61bb24203d431`. PCM analysis measured left/right peaks of −25.44 and −24.00 dBFS. The channel correlation was 0.305 and the RMS level of the difference between channels was −41.63 dBFS, confirming distinct stereo signals.

To substitute your own stereo WAV, run `wldac_player.exe --inspect your-file.wav` and select a bitrate listed for its sample rate. Inspection of this excerpt reported 990, 660 and 330 kbps with 990 as the default.
