// Litmus tests for CIM RowOp consistency / TSO violations:
//
// 1) Single-thread O3 > 8 KiB (CIM_ROW_SIZE) test:
//      ROWADD(C, A, B, 4096, 32)   // 16 KiB (2 rows), writes C[i] = expected
//      r1 = LOAD C[3000]           // offset 12 KiB >= CIM_ROW_SIZE (8 KiB)
//      r2 = LOAD C[0]              // offset 0      <  CIM_ROW_SIZE (8 KiB)
//    Forbidden outcome: r1 == old_val && r2 == expected (or r1 != expected)
//
// 2) Two-thread Message Passing (MP + RowOp) test:
//      Thread 0: ROWADD(C, A, B, 64, 32); [optional MFENCE]; STORE flag = round
//      Thread 1: wait(flag == round); r2 = LOAD C[0]
//    Forbidden under x86-TSO: Thread 1 sees flag == round, but C[0] is stale!
//
// Usage:
//   cim_test_litmus single [with_fence: 0|1]
//   cim_test_litmus mp     [with_fence: 0|1] [rounds]

#include "cim_core.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <pthread.h>

using namespace cim_core;

// ---------------------------------------------------------------------------
// Test 1: Single-thread O3 > 8 KiB (CIM_ROW_SIZE) RAW litmus test
// ---------------------------------------------------------------------------
static int run_single_thread_o3(bool with_fence, int rounds) {
    constexpr size_t N = 4096; // 4096 * 4B = 16 KiB (2 DRAM rows > 8 KiB)
    constexpr size_t IDX_HIGH = 3000; // byte offset 12000 >= 8192 (CIM_ROW_SIZE)
    constexpr size_t IDX_LOW  = 0;    // byte offset 0     <  8192

    auto* A = static_cast<int32_t*>(cim_malloc(N * sizeof(int32_t), 0));
    auto* B = static_cast<int32_t*>(cim_malloc(N * sizeof(int32_t), 0));
    auto* C = static_cast<int32_t*>(cim_malloc(N * sizeof(int32_t), 0));
    if (!A || !B || !C) {
        std::printf("cim_malloc failed\n");
        return 2;
    }

    int violations = 0;
    for (int round = 1; round <= rounds; ++round) {
        int32_t old_val = round * 10;
        int32_t a_val   = round;
        int32_t b_val   = round + 1;
        int32_t exp_val = a_val + b_val;

        for (size_t i = 0; i < N; ++i) {
            A[i] = a_val;
            B[i] = b_val;
            C[i] = old_val; // warm & dirty in L1/L2
        }

        volatile int32_t* vC = C;
        rowadd(C, A, B, N, 32);
        if (with_fence) {
            asm volatile("mfence" ::: "memory");
        }
        int32_t r1 = vC[IDX_HIGH]; // >= 8 KiB offset
        int32_t r2 = vC[IDX_LOW];  // <  8 KiB offset

        if (r1 != exp_val || r2 != exp_val) {
            ++violations;
            if (violations <= 5) {
                std::printf(
                    "  [FORBIDDEN] round=%d: r1(C[%zu])=%d, r2(C[%zu])=%d "
                    "(expected=%d, stale=%d)\n",
                    round, IDX_HIGH, r1, IDX_LOW, r2, exp_val, old_val);
            }
        }
    }

    std::printf(
        "Single-thread O3 >8KiB litmus (fence=%d, rounds=%d): %d/%d FORBIDDEN outcomes\n",
        with_fence ? 1 : 0, rounds, violations, rounds);
    return violations > 0 ? 1 : 0;
}

// ---------------------------------------------------------------------------
// Test 2: Two-thread Message Passing (MP + RowOp) TSO litmus test
// ---------------------------------------------------------------------------
struct MPArgs {
    int32_t* A;
    int32_t* B;
    int32_t* C;
    size_t N;
    int rounds;
    bool with_fence;
    alignas(64) std::atomic<int> init_ready{0};
    alignas(64) std::atomic<int> ready{0};
    alignas(64) std::atomic<int> flag{0};
    alignas(64) std::atomic<int> done{0};
    int violations = 0;
};

static void* consumer_thread(void* arg) {
    auto* mp = static_cast<MPArgs*>(arg);
    volatile int32_t* vC = mp->C;

    for (int round = 1; round <= mp->rounds; ++round) {
        // Wait for producer to initialize A, B, C for this round
        while (mp->init_ready.load(std::memory_order_acquire) < round) {}

        // Step 1: Warm C[0] into Thread 1's private L1D cache (reads old_val)
        int32_t warm = vC[0];
        (void)warm;

        // Tell Thread 0 that Thread 1 has cached C[0]
        mp->ready.store(round, std::memory_order_release);

        // Step 2: Litmus test consumer — wait for flag == round, then load C[0]
        int r1 = 0;
        while ((r1 = mp->flag.load(std::memory_order_acquire)) < round) {}
        int32_t r2 = vC[0];

        int32_t exp_val = round + (round + 1);
        if (r1 == round && r2 != exp_val) {
            ++mp->violations;
            if (mp->violations <= 5) {
                std::printf(
                    "  [FORBIDDEN TSO] round=%d: r1(flag)=%d, r2(C[0])=%d "
                    "(expected=%d, stale_warm=%d)\n",
                    round, r1, r2, exp_val, warm);
            }
        }

        mp->done.store(round, std::memory_order_release);
    }
    return nullptr;
}

static int run_mp_two_thread(bool with_fence, int rounds) {
    constexpr size_t N = 64; // 64 * 4B = 256B (well within 1 DRAM row!)
    auto* A = static_cast<int32_t*>(cim_malloc(N * sizeof(int32_t), 0));
    auto* B = static_cast<int32_t*>(cim_malloc(N * sizeof(int32_t), 0));
    auto* C = static_cast<int32_t*>(cim_malloc(N * sizeof(int32_t), 0));
    if (!A || !B || !C) {
        std::printf("cim_malloc failed\n");
        return 2;
    }

    MPArgs mp;
    mp.A = A;
    mp.B = B;
    mp.C = C;
    mp.N = N;
    mp.rounds = rounds;
    mp.with_fence = with_fence;

    pthread_t t1;
    if (pthread_create(&t1, nullptr, consumer_thread, &mp) != 0) {
        std::printf("pthread_create failed\n");
        return 2;
    }

    for (int round = 1; round <= rounds; ++round) {
        if (round > 1) {
            // Wait until consumer finished previous round
            while (mp.done.load(std::memory_order_acquire) < round - 1) {}
        }
        for (size_t i = 0; i < N; ++i) {
            A[i] = round;
            B[i] = round + 1;
            C[i] = round * 10;
        }
        mp.init_ready.store(round, std::memory_order_release);

        // Wait for Thread 1 to warm C[0] in its private L1D
        while (mp.ready.load(std::memory_order_acquire) < round) {}

        // Producer litmus sequence: ROWADD then STORE flag = round
        rowadd(C, A, B, N, 32);
        if (with_fence) {
            asm volatile("mfence" ::: "memory");
        }
        mp.flag.store(round, std::memory_order_release);
    }

    pthread_join(t1, nullptr);

    std::printf(
        "2-thread MP+RowOp litmus (fence=%d, rounds=%d): %d/%d FORBIDDEN TSO outcomes\n",
        with_fence ? 1 : 0, rounds, mp.violations, rounds);
    return mp.violations > 0 ? 1 : 0;
}

int main(int argc, char** argv) {
    const char* mode = argc > 1 ? argv[1] : "single";
    bool with_fence  = argc > 2 ? (std::atoi(argv[2]) != 0) : false;
    int rounds       = argc > 3 ? std::atoi(argv[3]) : 5;

    if (std::strcmp(mode, "single") == 0) {
        return run_single_thread_o3(with_fence, rounds);
    } else if (std::strcmp(mode, "mp") == 0) {
        return run_mp_two_thread(with_fence, rounds);
    } else {
        std::printf("Usage: %s [single|mp] [with_fence: 0|1] [rounds]\n", argv[0]);
        return 2;
    }
}
