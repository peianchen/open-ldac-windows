# SPDX-License-Identifier: Apache-2.0
"""Summarize one isolated, single-device lab case using saved probe output."""
import argparse
import json
from pathlib import Path


def read_report(directory, name):
    with (directory / (name + ".json")).open(encoding="utf-8-sig") as stream:
        return json.load(stream)


def unsigned(report, field, limit):
    value = report[field]
    if type(value) is not int or not 0 <= value <= limit:
        raise ValueError(f"invalid {field}")
    return value


def summarize(directory):
    # The caller captures both endpoints on the same loaded device while this
    # case is its only opener. Device-level counters cannot identify a caller.
    snapshots = [read_report(directory, tag + "-diagnostics")
                 for tag in ("before", "final")]
    for report in snapshots:
        if report['diagnostics_abi'] != 1 or report['removed'] is not False:
            raise ValueError('expected live device and diagnostics ABI 1')
    fields = ("open_send_attempts", "open_completions", "open_failures")
    changes = {}
    for field in fields:
        low, high = [unsigned(report["events"], field, 2**64 - 1)
                     for report in snapshots]
        if high < low:
            raise ValueError(f"{field} decreased; start a new observation window")
        changes[field] = high - low

    playback = read_report(directory, "playback")
    result = {"open_event_deltas": changes, "win32_error": playback["win32_error"],
              "media_packets": playback["media_packets"], "lower_ntstatus": None,
              "negative_response": None}
    names = ("before-open-diagnostics", "final-open-diagnostics")
    present = [(directory / (name + ".json")).is_file() for name in names]
    if not any(present):
        result["attribution"] = "detail_unavailable"
        return result
    if not all(present):
        raise ValueError("incomplete OPEN diagnostic snapshot pair")
    before, after = [read_report(directory, name) for name in names]
    for report in (before, after):
        if report["open_diagnostics_abi"] != 1:
            raise ValueError("unsupported OPEN diagnostics ABI")
    sequences = [unsigned(report, "completion_sequence", 2**64 - 1)
                 for report in (before, after)]
    if sequences[1] < sequences[0]:
        raise ValueError("OPEN sequence decreased; start a new observation window")
    # A settled device increments both values once per lower OPEN completion.
    # Equal deltas alone can match snapshots copied from a different window.
    aligned = all(sequence == report["events"]["open_completions"]
                  for sequence, report in zip(sequences, snapshots))
    if not aligned or any(changes[field] != 1 for field in fields):
        result["attribution"] = "no_unique_failed_open"
        return result
    status = unsigned(after, "lower_ntstatus", 2**32 - 1)
    if status < 0x80000000:  # NT_SUCCESS when interpreted as a signed NTSTATUS.
        raise ValueError("successful lower status conflicts with failed OPEN")
    result["lower_ntstatus"] = f"0x{status:08X}"
    if after["negative_response"] is not None:
        response = unsigned(after, "negative_response", 0xffff)
        if status != 0xC00000D0 or response not in (2, 3, 4):
            raise ValueError("unexpected L2CAP rejection response for lower status")
        result["negative_response"] = response
    result["attribution"] = "single_failed_open_in_window"
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("case_directory", type=Path)
    args = parser.parse_args()
    try:
        print(json.dumps(summarize(args.case_directory), indent=2))
    except (OSError, ValueError, KeyError, TypeError) as exc:
        parser.exit(1, f"Cannot interpret case evidence: {exc}\n")


if __name__ == "__main__":
    main()
