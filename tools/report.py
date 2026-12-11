"""Prints the result tables of README.md from the JSON files in results/ (so every number can be traced).

    uv run python report.py
"""

from __future__ import annotations

import json
from pathlib import Path

RESULTS = Path(__file__).resolve().parents[1] / "results"
DATE = "2026-11-01"


def load(name: str) -> dict:
    return json.loads((RESULTS / name).read_text())


def ns(x: float) -> str:
    return f"{x:,.0f} ns" if x < 1_000 else f"{x / 1_000:,.1f} µs"


def replay() -> str:
    t, t3, n = load("replay_throughput.json"), load("replay_throughput_top3.json"), load("numba_baseline.json")
    rows = [
        ("C++, read best bid/ask after each event", t["compute_seconds_median"], t["ns_per_message_median"],
         t["messages_per_second_median"]),
        ("C++, copy top 3 levels per side after each event", t3["compute_seconds_median"],
         t3["ns_per_message_median"], t3["messages_per_second_median"]),
        ("Python/Numba (lob-microstructure-research kernel), same work", n["replay_seconds_median"],
         n["ns_per_message_median"], n["messages_per_second_median"]),
    ]
    out = ["| Replay of the whole day (79,438,130 updates) | Seconds | ns per update | Updates per second |",
           "|---|---:|---:|---:|"]
    out += [f"| {name} | {s:.3f} | {per:.2f} | {rate / 1e6:,.0f} M |" for name, s, per, rate in rows]
    speedup = n["replay_seconds_median"] / t3["compute_seconds_median"]
    out.append("")
    out.append(f"Same work, C++ vs Numba: {speedup:.2f}x. Median of {t['passes']} passes; reading the file "
               f"(not timed above) takes {t['file_read_seconds_median']:.2f} s. Heap allocations in the C++ "
               f"replay loop: {t['heap_allocations_in_replay_loop']}.")
    return "\n".join(out)


def latency() -> str:
    u, e = load("replay_update_latency.json"), load("replay_event_latency.json")
    out = ["| Timed unit | Count | p50 | p90 | p99 | p99.9 | max |", "|---|---:|---:|---:|---:|---:|---:|"]
    for name, h in (("one update (clock ticks are 41.7 ns)", u["update_ns"]),
                    ("one exchange event: its updates + top of book", e["event_ns"]),
                    ("one event divided by its number of updates", e["event_ns_per_update"])):
        out.append(f"| {name} | {h['count']:,} | {ns(h['p50'])} | {ns(h['p90'])} | {ns(h['p99'])} | "
                   f"{ns(h['p99_9'])} | {ns(h['max'])} |")
    out.append("")
    out.append(f"Clock: resolution {u['clock_resolution_ns']} ns, one read {u['clock_call_ns']:.1f} ns. "
               f"Two clock reads with nothing in between: p50 {ns(u['empty_timer_ns']['p50'])}, "
               f"p99.9 {ns(u['empty_timer_ns']['p99_9'])}.")
    return "\n".join(out)


def network() -> str:
    runs = [("0%", "network_drop_0"), ("0.1%", "network_drop_0.001"), ("1%", "network_drop_0.01"),
            ("0% at full speed", "network_full_speed")]
    out = ["| Packets dropped by the publisher | Pace (updates/s) | Updates lost in total | Gaps detected | "
           "Recoveries | Recovery time p50 / p99 / max | Checkpoints matching the replay |",
           "|---|---:|---:|---:|---:|---:|---:|"]
    for label, d in runs:
        h, p, v = load(f"{d}/handler.json"), load(f"{d}/publisher.json"), load(f"{d}/verify.json")
        r = h["recovery_us"]
        rec = "-" if r["count"] == 0 else f"{r['p50']} / {r['p99']} / {r['max']:,} µs"
        out.append(f"| {label} | {p['messages_per_second'] / 1e6:.1f} M | {h['messages_never_received']:,} "
                   f"({p['messages_dropped']:,} on purpose) | {h['gaps']:,} | {h['recoveries']:,} | {rec} | "
                   f"{v['matched']:,} of {v['checkpoints']:,} |")
    return "\n".join(out)


def validation() -> str:
    v = load(f"validation_{DATE}.json")
    rows = [
        ("lob-microstructure-research (Python/Numba): top 3 levels per side after every event",
         v["python_project_top3_every_event"]),
        ("Tardis `book_snapshot_25`: all 25 levels per side, every 100th snapshot",
         v["tardis_snapshots_top25_sampled"]),
        ("Tardis `book_snapshot_25`: top 3 levels per side, every snapshot", v["tardis_snapshots_top3_all"]),
        ("Tardis `quotes`: best bid and ask, price and size", v["tardis_quotes_best_bid_ask"]),
    ]
    out = ["| C++ book compared with | Compared | Exact match |", "|---|---:|---:|"]
    out += [f"| {name} | {r['compared']:,} | {r['exact_match_pct']:g}% |" for name, r in rows]
    out.append(f"| crossed book (best bid >= best ask) after an event | {v['cpp_events']:,} | "
               f"{v['cpp_crossed_events']} occurrences |")
    return "\n".join(out)


def stats() -> str:
    s = load(f"book_stats_BTCUSDT_{DATE}.json")
    d = s["distance_to_own_best_ticks_pct"]
    out = [f"Price range of the updates: {s['price_min_usdt']:,} to {s['price_max_usdt']:,} USDT; "
           f"up to {s['levels_max_bid']:,} bid and {s['levels_max_ask']:,} ask levels; "
           f"{s['updates_outside_window']} updates ({s['updates_outside_window_pct']:.4f}%) outside the "
           "2^21-tick window.",
           "", "| Distance from the update to its side's best price (ticks) | Share of updates |", "|---|---:|"]
    out += [f"| {k} | {v:.2f}% |" if v >= 0.01 else f"| {k} | {v:.4f}% |" for k, v in d.items()]
    g = s["gap_to_next_level_ticks_pct"]
    out += ["", f"When the best level empties ({s['best_level_emptied']:,} times), the next level is "
            f"1-9 ticks away in {g['1-9']:.1f}% of cases; the largest gap is "
            f"{s['gap_to_next_level_max_ticks']:,} ticks."]
    return "\n".join(out)


def main() -> None:
    for title, f in (("Replay", replay), ("Latency", latency), ("Network", network), ("Validation", validation),
                     ("Book statistics", stats)):
        print(f"### {title}\n\n{f()}\n")


if __name__ == "__main__":
    main()
