# Design decisions log

Write one entry per decision or optimization. Interviewers love this.

## Template

### YYYY-MM-DD: <decision>
- **Context:** what problem or measurement prompted it
- **Options considered:**
- **Choice and why:**
- **Result:** before → after (throughput, p50/p99 latency), how measured

---

### 2026-12-14: Baseline data structures
- **Context:** need a correct reference implementation before optimizing.
- **Choice:** `std::map` per side, `std::list` per level, `unordered_map` id index.
- **Result:** baseline numbers TBD in week 2.
