"""Prints one line per probe case from one or more results .jsonl files.

usage: python summarize.py results/*.jsonl
"""
import json
import sys

SIGNALS = {135: "SIGBUS (Linux)", 138: "SIGBUS (macOS)", 137: "killed (timeout)", 139: "SIGSEGV",
           -1073741818: "EXCEPTION_IN_PAGE_ERROR", 3221225478: "EXCEPTION_IN_PAGE_ERROR"}

DETAIL = ["first_fault_page", "expected_capacity_pages", "faults", "refaults", "fallbacks_to_anon",
          "swap_failures", "store_completed_in_memory", "flush_ok", "flush_error", "sync_ok", "sync_error",
          "second_sync_ok", "second_sync_error", "readback_lost_before_fault", "checkpoint_ok", "checkpoint_bad",
          "later_pages_present", "later_pages_zero", "clone_error", "error", "anon_copy_wrong_reads",
          "private_remap_wrong_reads", "allocated_initial", "allocated_after_mapped_store", "allocated_after_flush"]


def main(paths):
    for path in paths:
        print(f"== {path}")
        results = {}
        for line in open(path, encoding="utf-8"):
            line = line.strip()
            if not line.startswith("{"):
                continue
            d = json.loads(line)
            label = d.get("label", "?")
            if d.get("event") == "result":
                results[label] = d
            elif d.get("event") == "exit":
                r = results.pop(label, None)
                status = d.get("status")
                if r is None:
                    print(f"{label:34} exit {status} {SIGNALS.get(status, '')}")
                    continue
                extra = " ".join(f"{k}={r[k]}" for k in DETAIL if k in r)
                tail = "" if status == 0 else f" [exit {status} {SIGNALS.get(status, '')}]"
                print(f"{label:34} {r.get('outcome', '?'):34} {extra}{tail}")
            elif d.get("event") in ("skipped", "timeout"):
                print(f"{label:34} {d['event']}: {d.get('reason', '')}")


if __name__ == "__main__":
    main(sys.argv[1:])
