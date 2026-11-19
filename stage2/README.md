# Stage 2 sketches

These headers are the design for writes: copy-up, whiteouts, rename and
crash ordering. Nothing here is compiled. `DESIGN.md` explains them.

| File | What it will become |
|---|---|
| `txn.h` | Slots, plans, the executor and mount-time recovery (`txn_plan.c`, `txn_exec.c`) |
| `copyup.h` | `copyup_ensure` and `copyup_ensure_dir` (`copyup.c`) |
| `layer-changing.h` | The functions of `layer.h` that change the upper layer, each behind `layer_fault_gate` |
| `node-mut.h` | The mutation lock and the node transitions of `node.h` |

Stage 1 built the types these headers lean on (`struct netnode` with its
five states, both cache keys, `gen`, `detached`, `struct probe`,
`struct merge`, `struct dirsnap`, `struct ovl_open`) so that stage 2 adds
transitions and does not change them. `DESIGN.md`, section
"Implementation reconciliation", lists where stage 1 departed from the
sketch.
