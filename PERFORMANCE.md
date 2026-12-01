# chtest performance optimization record

The runner prepares a case-folding and substring skip table once per run, avoids
sorting already ordered priorities, reuses output allocations between cases, and
reuses watchdog threads for timed attempts. Assertion counters still update
immediately; retries, priority order and cooperative cancellation keep their
existing behavior. The implementation remains a single C++17 header using
standard-library threads, clocks and synchronization, with no new dependency.

Completed cases recycle buffer capacity on their worker; the capacity is released
when the run finishes. Empty output does not allocate a payload buffer. Each timed
worker reuses a watchdog across attempts and cases. Finishing an attempt
synchronously disarms its deadline before the next attempt can start.

## Reproducing the benchmarks

Enable `CHTEST_BUILD_BENCHMARKS` in a Release build. Compile the **same version** of
`test/benchmarks.cpp` against each header being compared; older benchmark sources
do not implement all probes. For example, with Clang or GCC:

```sh
mkdir -p build/baseline-include
git show 35485db:include/chtest.hpp > build/baseline-include/chtest.hpp
c++ -std=c++17 -O3 -DNDEBUG -pthread -I build/baseline-include test/benchmarks.cpp -o build/benchmark-before
c++ -std=c++17 -O3 -DNDEBUG -pthread -I include test/benchmarks.cpp -o build/benchmark-after
python3 tools/benchmark.py --before build/benchmark-before --after build/benchmark-after \
  --runs 21 --repetitions 80 \
  --modes assertions params unfiltered scheduler scheduler-serial timed filter output-cases output output-small-buffer output-formatted subcases sequences contains diagnostics \
  --output build/performance-comparison.json
```

Windows benchmark builds link `psapi` through CMake. The Python driver uses only
the standard library, validates workload counts and output volume, alternates
before/after order, and saves raw samples, medians and executable hashes. CPU
pinning is optional and available only on platforms that support it. Filtering
happens once per process; `--repetitions` repeats selected cases after filtering.

## December 2026 results

The baseline was commit `35485db`. Measurements used an Apple M4 Max running macOS arm64 with AppleClang 17 and C++17 at `-O3 -DNDEBUG`. Both executables used the same probe source. Each row covers 21 alternating before/after pairs after warmup, with 80 repetitions per process. Times cover `run()`. The filter runs once per process. Registration and process startup precede the timer.

| Workload | Before (ms) | After (ms) | Time saved | Paired savings, middle 50% |
| --- | ---: | ---: | ---: | ---: |
| Quiet binary assertions | 28.740 | 28.680 | 0.2% | -0.7% to 0.8% |
| Parameterized cases | 2.684 | 2.306 | 14.1% | 11.0% to 19.1% |
| Unfiltered serial cases | 20.317 | 17.624 | 13.3% | 11.1% to 18.2% |
| Four-worker scheduling | 50.440 | 50.105 | 0.7% | -8.5% to 5.0% |
| Filtered serial scheduling | 20.400 | 17.523 | 14.1% | 13.5% to 15.9% |
| Short cases with deadlines | 105.037 | 27.306 | 74.0% | 72.0% to 74.3% |
| Sparse name filter | 0.274 | 0.194 | 29.0% | 22.7% to 30.3% |
| Output across short cases | 134.658 | 109.623 | 18.6% | 17.4% to 20.1% |
| Buffered text | 148.821 | 115.551 | 22.4% | 21.3% to 25.3% |
| 1 KiB output buffer | 171.092 | 139.684 | 18.4% | 15.4% to 20.6% |
| 8 KiB numeric/text messages | 129.615 | 125.313 | 3.3% | 1.8% to 4.9% |
| Subcase replay | 126.051 | 85.955 | 31.8% | 30.6% to 33.8% |
| Equal 8,192-element integer sequences | 56.094 | 12.118 | 78.4% | 77.0% to 79.4% |
| Mixed-sign lookup with the match last among 8,192 integers | 43.960 | 6.350 | 85.6% | 85.5% to 85.7% |
| Intentional failing integer checks | 11.819 | 5.496 | 53.5% | 52.3% to 55.9% |

Time saved compares the two medians. The last column shows the spread of paired time savings across the middle half of samples. Four-worker scheduling varied with system load. Peak RSS is a process high-water mark. Changes in the median ranged from -0.031 to +0.016 MiB across the workloads.

A separate minimal single-header consumer compiled and linked in 865 ms before and 854 ms after (11 alternating pairs after warmup). Its executable measured 136,608 and 135,904 bytes respectively. Both ran successfully. The source header grew from 84,822 to 91,752 bytes.

### Changes and follow-up measurements

- The watchdog can sleep through a cancellation or a later replacement deadline. An earlier deadline wakes it, and finishing an attempt still checks expiration under the timer mutex.
- Short cases restore their caller's shared ownership before checking for reuse. Ordinary cases avoid writes to empty subcase storage. The filter indexes skip distances by the original input byte, and subcase replay keeps discovery work outside the frequent match check.
- Short output messages initialize the bytes they use. Integer diagnostics use decimal conversion in the classic locale and stream formatting with a custom locale.
- Contiguous integer sequences skip equal blocks before locating the exact mismatch. Mixed-sign membership checks validate representability and scan independent groups of values. Short inputs, block boundaries, early and late matches, and generic iterators were checked separately.
- A direct traversal of the registry saved index storage on an unfiltered run but slowed the four-worker probe in repeated comparisons. The final runner retains the shared ordered queue. Padding the queue cursor and aligning the aggregate counters also gave no consistent scheduling improvement.
- A final width sweep compared 32, 64 and 128-byte membership blocks and 512, 1,024 and 2,048-byte equality blocks. Across inputs of 16 to 32,768 integers, changing the selected widths accelerated some sizes or mismatch positions and slowed others. The final widths are 64 and 1,024 bytes.

### Validation

C++17 Release, C++20 Release, ASan/UBSan and TSan each passed 16/16 CTest tests on arm64. The concurrency, output and performance regression executables also passed ten consecutive TSan runs each. The macOS x86_64 C++17 test executables and both installed-package layouts passed under Rosetta. A separate Rosetta comparison (9 alternating pairs, 30 repetitions) recorded lower median elapsed times on all 15 probes. Linux and Windows remain covered by the CI configuration and were not run locally.

The Apple allocation probe now intercepts sized delete even when the compiler omits its feature macro. With the old probe, Apple TSan reported 952 retained bytes during string growth on the baseline header. With the corrected probe the same workload reported zero bytes, with the original allocation limits in force.

## October 2026 results

Measured on macOS arm64 with AppleClang 17, C++17 `-O3 -DNDEBUG`, against `9df7f4d`
on 2026-10-13 (9 samples, 20 repetitions, median elapsed time):

| Workload | Before | After | Elapsed-time reduction |
| --- | ---: | ---: | ---: |
| 4,096 short cases with deadlines | 1,284.88 ms | 18.00 ms | 98.6% |
| Sparse selection among 32,769 registered probe cases | 5.08 ms | 1.16 ms | 77.2% |
| 4,096 cases with buffered output | 47.79 ms | 34.52 ms | 27.8% |
| Serial short-case scheduling | 5.45 ms | 5.05 ms | 7.2% |
| Parallel short-case scheduling | 7.44 ms | 6.63 ms | 10.8% |
| Parameterized cases | 0.701 ms | 0.676 ms | 3.5% |
| Quiet assertions | 7.16 ms | 7.18 ms | -0.3% |
| Subcase replay | 33.34 ms | 32.86 ms | 1.4% |
| Buffered output | 41.40 ms | 37.24 ms | 10.1% |
| Small-buffer output | 40.68 ms | 42.42 ms | -4.3% |
| Large numeric/text messages | 33.24 ms | 33.92 ms | -2.0% |

These are synthetic workloads on one machine, not cross-platform speed guarantees.
Sub-millisecond runs and allocation-heavy output vary with system load; use longer
runs when investigating small differences. Negative reductions indicate slower
samples; improvements are concentrated in the changed paths. Peak memory was
similar or lower (the largest increase was 0.02 MiB).

### October validation

Local C++17, C++20 and ASan/UBSan runs each passed all 16 CTest tests.
The TSan run passed 15/16, including 10 repeated runs of each concurrency, output and
performance regression test. Its allocation-counting probe reports retained bytes
during string growth on both the baseline and optimized headers under Apple TSan;
the same memory contracts pass in ordinary and ASan/UBSan builds. Linux/Windows
validation is configured in CI and was not executed on this macOS host.
