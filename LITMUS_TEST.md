# CIM RowOp Consistency / TSO Litmus Tests

This document records the litmus tests, pseudocode, and empirical gem5 results verifying consistency and x86-TSO behavior for PIM/CIM `RowOp` instructions in `gem5-CIMD`.

* **Test source:** `tests/test-progs/cim/src/cim_test_litmus.cpp`
* **Compiled binary:** `tests/test-progs/cim/bin/cim_test_litmus`
* **2-core cached config:** `configs/cim/cim_cpu_2core.py` (2× `X86O3CPU`, private 32 KiB L1I/L1D per core, shared 256 KiB L2, `DDR4_2400_8x8`)

---

## 1. Two-Thread Message Passing (`MP + RowOp`)

### Pseudocode
**Initial state:**
* `A[0..63] = round`, `B[0..63] = round + 1`, `C[0..63] = round * 10` (allocated via `cim_malloc` in the same DRAM subarray)
* `flag = 0` (normal shared variable)
* Pre-condition: Thread 1 reads `C[0]` once to warm `C[0] = round * 10` into Core 1's private L1D cache.

```text
Thread 0 (Core 0)                                  Thread 1 (Core 1)
----------------------------------------------     ---------------------------------
ROWADD(dst=C, src1=A, src2=B, size=64, n=32)       while (r1 = LOAD flag) < round {}
[optional MFENCE]                                  r2 = LOAD C[0]
STORE flag = round
```

* **Expected under x86-TSO (and SC):** `r2 == (2 * round + 1)` whenever `r1 == round`.
* **Forbidden under x86-TSO:** `r1 == round && r2 == round * 10` (stale value).

### Observed Results (`X86O3CPU`, 2 cores)

| Variant | Rounds | Forbidden TSO Outcomes |
|---|---|---|
| Without `mfence` (`mp 0 5`) | 5 | **5 / 5 FORBIDDEN** |
| With `mfence` (`mp 1 5`) | 5 | **5 / 5 FORBIDDEN** |

Actual output (identical with and without `mfence`):
```text
[FORBIDDEN TSO] round=1: r1(flag)=1, r2(C[0])=10 (expected=3, stale_warm=10)
[FORBIDDEN TSO] round=2: r1(flag)=2, r2(C[0])=20 (expected=5, stale_warm=20)
[FORBIDDEN TSO] round=3: r1(flag)=3, r2(C[0])=30 (expected=7, stale_warm=30)
[FORBIDDEN TSO] round=4: r1(flag)=4, r2(C[0])=40 (expected=9, stale_warm=40)
[FORBIDDEN TSO] round=5: r1(flag)=5, r2(C[0])=50 (expected=11, stale_warm=50)
2-thread MP+RowOp litmus (fence=0, rounds=5): 5/5 FORBIDDEN TSO outcomes
2-thread MP+RowOp litmus (fence=1, rounds=5): 5/5 FORBIDDEN TSO outcomes
```

### Root Cause
1. `RowOp` is issued as an uncacheable store to placeholder address `paddr = 0` (`src/arch/x86/isa/microops/rowbit.isa`, `src/cpu/o3/lsq.cc`).
2. `Cache::prepareRowOp()` (`src/mem/cache/cache.cc`) evicts operand blocks from **Core 0's** L1D (and shared L2), but because the packet traverses `CoherentXBar` with `pkt->getAddr() == 0`, **no snoop invalidation is sent to Core 1's private L1D** for `C`.
3. Adding `mfence` on Core 0 only drains Core 0's Store Queue; it does not invalidate Core 1's private L1D, so `r2 = LOAD C[0]` still hits Core 1's stale L1D line.

---

## 2. Single-Thread O3 Multi-Row (`> 8 KiB`) RAW Test

### Pseudocode
**Initial state:**
* `A[0..4095] = round`, `B[0..4095] = round + 1`, `C[0..4095] = round * 10` (`4096 * 4 B = 16 KiB` = 2 DRAM rows, exceeding `CIM_ROW_SIZE = 8192 B`)

```text
Thread 0 (Single X86O3CPU)
----------------------------------------------------
ROWADD(dst=C, src1=A, src2=B, size=4096, n=32)
[optional MFENCE]
r1 = LOAD C[3000]     // offset 12 KiB >= CIM_ROW_SIZE (8 KiB)
r2 = LOAD C[0]        // offset 0      <  CIM_ROW_SIZE (8 KiB)
```

* **Forbidden outcome:** `r1 != expected` (e.g., `r1 == round * 10 && r2 == expected`).

### Observed Results (`X86O3CPU`, 1 core)

| Config | Variant | Rounds | Forbidden Outcomes |
|---|---|---|---|
| `configs/cim/cim_cpu.py` (cached) | Without / With `mfence` | 5 | `0 / 5` |
| `configs/cim/cim.py` (no cache) | Without / With `mfence` | 5 | `0 / 5` |

### Analysis
In `src/cpu/o3/lsq_unit.cc`, the Store Queue overlap check for `RowOp` hardcodes `st_addr_high = addrs->dest + CIM_ROW_SIZE` (8192 B), so loads at offsets `>= 8 KiB` do not stall in the LSQ. In these runs, `0/5` violations occurred because `IsSerializeAfter` stalls `Rename`, giving `writebackStores()` enough cycles to push `ROWADD` into `L1DCache` (where `write_buffers = 400` absorbed the evictions without retry) before `LOAD C[3000]` reached the LSQ. The hole remains exposed whenever `ROWADD` is stalled in the Store Queue (e.g., under write-buffer backpressure).

---

## Reproduction Commands

```bash
# 2-thread MP + RowOp without fence (5/5 FORBIDDEN TSO outcomes)
build/X86/gem5.opt configs/cim/cim_cpu_2core.py --cpu o3 \
  --cmd "tests/test-progs/cim/bin/cim_test_litmus mp 0 5"

# 2-thread MP + RowOp with mfence (still 5/5 FORBIDDEN TSO outcomes)
build/X86/gem5.opt configs/cim/cim_cpu_2core.py --cpu o3 \
  --cmd "tests/test-progs/cim/bin/cim_test_litmus mp 1 5"

# Single-thread O3 >8KiB test
build/X86/gem5.opt configs/cim/cim_cpu.py --cpu o3 \
  --cmd "tests/test-progs/cim/bin/cim_test_litmus single 0 5"
```
