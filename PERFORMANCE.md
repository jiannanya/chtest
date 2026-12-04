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
git show 4ea1e83:include/chtest.hpp > build/baseline-include/chtest.hpp
c++ -std=c++17 -O3 -DNDEBUG -pthread -I build/baseline-include test/benchmarks.cpp -o build/benchmark-before
c++ -std=c++17 -O3 -DNDEBUG -pthread -I include test/benchmarks.cpp -o build/benchmark-after
python3 tools/benchmark.py --before build/benchmark-before --after build/benchmark-after \
  --runs 21 --repetitions 80 \
  --modes byte-diagnostics case-headers list list-long nested empty-mock assertions verbose verbose-color params unfiltered scheduler scheduler-serial timed filter output-cases output output-small-buffer output-formatted output-manipulators subcases sequences mixed-sequences contains integer-contains diagnostics \
  --output build/performance-comparison.json
```

Windows benchmark builds link `psapi` through CMake. The Python driver uses only
the standard library, validates workload counts and output volume, alternates
before/after order, and saves raw samples, medians and executable hashes. CPU
pinning is optional and available only on platforms that support it. Filtering
happens once per process; `--repetitions` repeats selected cases after filtering.

## Formatted output reproduction and follow-up

On the Apple M4 Max with AppleClang 17, the previous arm64 same-process 2.62% slowdown did not reproduce consistently. Rerunning the original executable twice gave **0.46% slower** and **0.51% faster** medians across 35 pairs each. Reversing the link order of its original object files gave **1.01% slower**. The respective 95% sign-test intervals for elapsed-time savings were [-4.44, +1.81], [-1.38, +2.18] and [-3.45, +0.38] percent. Repeating the entire three-run check gave -0.33%, +0.25% and +0.23%, respectively, again with all intervals including zero. Fresh builds of the two old headers gave -1.42% and -0.74% in the two link orders. Compiling the same input header on both sides gave +0.53% and -1.82%. All four intervals also included zero.

The table compares the final header with the starting header of this follow-up (`d92bd20c`). In each process the two headers use separate namespaces, share a user-initiated QoS thread and alternate invocation order. After one warm-up pair, each of 31 pairs emitted 300,000 messages per side. Each message contained a numeric prefix, a colon, 8,192 payload bytes and a newline. Positive values indicate lower elapsed time. Brackets give a distribution-free 95% interval for the median paired saving.

| Architecture and object link order | Elapsed saving | Thread CPU saving |
| --- | ---: | ---: |
| arm64, baseline first | +2.63% [+1.48, +5.09] | +2.62% [+1.51, +5.05] |
| arm64, candidate first | +4.26% [+3.00, +6.07] | +4.36% [+3.04, +6.06] |
| Rosetta x86_64, baseline first | +7.78% [+7.40, +8.00] | +7.78% [+7.44, +7.99] |
| Rosetta x86_64, candidate first | +7.97% [+7.48, +8.20] | +7.95% [+7.50, +8.19] |

The same final executables were run a second time. Pooling the two sessions gives 62 pairs per architecture and link order. The individual pairs retain their original execution order.

| Architecture | Elapsed saving, baseline linked first | Elapsed saving, candidate linked first |
| --- | ---: | ---: |
| arm64 | +5.12% [+2.63, +5.77] | +3.91% [+2.63, +5.82] |
| Rosetta x86_64 | +7.86% [+7.59, +8.19] | +8.24% [+8.11, +8.71] |

Against the header preceding the original slowdown report (`1c182ef8`), the final header saved 3.79% and 1.35% on arm64 in the same two link orders. The stream now writes plain and formatted operands into one contiguous message. Up to 256 bytes fit inline. The allocation test verifies that an integer prefix, the 8 KiB payload and a newline use one payload allocation, released when the message is sent. Successful uncolored assertion macros send the complete literal line directly. Regression tests compare output bytes, ANSI sequences, sink callback boundaries and number formatting.

The full run used fresh processes, 26 workloads, 15 alternating pairs with 60 repetitions on arm64, and nine pairs with 32 repetitions under Rosetta. These values are median paired elapsed-time savings relative to the start of this follow-up.

| Workload | arm64 | Rosetta x86_64 |
| --- | ---: | ---: |
| `unfiltered` | +0.15% | +1.59% |
| `assertions` | +0.36% | +0.68% |
| `sequences` | +1.13% | +0.03% |
| `mixed-sequences` | +0.23% | +0.86% |
| `verbose` | +7.38% | +1.67% |
| `verbose-color` | +3.04% | +1.14% |
| `contains` | -0.45% | +22.69% |
| `integer-contains` | +2.23% | +0.75% |
| `diagnostics` | +11.02% | +10.35% |
| `byte-diagnostics` | +11.20% | +6.49% |
| `empty-mock` | +14.60% | +9.83% |
| `nested` | -2.73% | +3.85% |
| `list` | -1.95% | +1.09% |
| `list-long` | +59.48% | +68.08% |
| `case-headers` | +5.31% | -1.29% |
| `params` | -1.01% | +1.55% |
| `scheduler` | +2.54% | +13.65% |
| `scheduler-serial` | +2.79% | -0.22% |
| `timed` | +0.52% | -4.06% |
| `filter` | +3.52% | +6.84% |
| `output-cases` | +5.40% | +4.50% |
| `output` | +9.01% | +6.16% |
| `output-small-buffer` | +8.51% | +3.79% |
| `output-formatted` | +6.30% | +8.27% |
| `output-manipulators` | +3.39% | +6.11% |
| `subcases` | +0.44% | -0.18% |

On arm64, the same-process test using `std::hex`, field width and fill saved +0.63% [-0.92, +2.05] and +2.89% [+2.02, +5.28] in the two link orders. The original `output-formatted` probe exercises the decimal integer fast path. Plain verbose assertions gave +4.84% [+4.23, +5.49] and +4.08% [+2.74, +4.73] and colored verbose assertions gave +4.87% [+4.46, +5.62] and +3.52% [+2.84, +3.82].

Two Rosetta workloads slowed in an intermediate build. In 41-pair runs mixed-sign membership took 4.77% longer and the argument-free mock took 4.24% longer. The final implementation keeps the 64-byte scan groups and tests 32-bit elements for a zero XOR using an unsigned minimum. Inputs outside the element range still fail the search. A void mock with no installed implementation returns after recording the call under its existing mutex. Array-size and hit-position sweeps covered empty input through 8,192 elements, including early, middle, late and absent matches. For a long absent or last-element match both link orders saved around 26% under Rosetta. Arm64 long scans stayed close to baseline. Five mock configurations were profiled with both link orders, including callbacks and disabled or bounded history.

The following follow-ups used 41 alternating fresh-process pairs with 100 repetitions each. Each interval refers to the paired median for that workload.

| Workload | arm64 | Rosetta x86_64 |
| --- | ---: | ---: |
| `list-long` | +62.53% [+57.83, +64.83] | +68.58% [+68.43, +68.97] |
| `contains` | +0.22% [-0.03, +0.92] | +24.05% [+23.64, +24.23] |
| `scheduler` | -3.02% [-7.03, +5.75] | — |
| `sequences` | -2.73% [-8.45, +0.77] | — |
| `nested` | +2.53% [-5.01, +5.38] | — |
| `list` | -1.81% [-16.24, +6.77] | +2.00% [-4.17, +4.53] |
| `empty-mock` | +11.30% [+8.54, +13.82] | +10.88% [+8.02, +11.81] |
| `subcases` | — | +0.11% [-3.79, +4.03] |
| `timed` | — | -0.54% [-4.82, +3.54] |

The same-process arm64 `nested` follow-up (baseline first) gave -0.02% [-1.40, +1.03].

The same-process arm64 `nested` follow-up (candidate first) gave +0.21% [-0.71, +1.49].

The same-process x86_64 `nested` follow-up (baseline first) gave +0.20% [-1.04, +1.40].

The same-process x86_64 `nested` follow-up (candidate first) gave -0.25% [-0.82, +0.43].

Listing case names uses a 256-byte inline row and a reusable allocation bounded at 4 KiB. Oversized rows are emitted and released individually. The allocation test alternates 2,048-byte and 16-byte names containing NULs, then lists a 1 MiB name and another short name. It verifies a complete callback per name, two large allocations in total, release of the oversized row before the last callback and no retained bytes after listing. An intermediate version kept its longest string until the list ended. That version saved 61.5% / 68.6% on 511-byte names but took 7.85% / 26.37% longer when only one of 2,048 names was 1 MiB (arm64 / Rosetta). The final bounded implementation was selected after comparing both distributions.

A separate 15-pair listing sweep covered zero and one case, short names, the inline boundary, lengths increasing from 2 to 2,049 bytes, mixed short/long names and a single 1 MiB outlier. Every invocation verified the exact total number of delivered bytes.

| Listing shape | arm64 | Rosetta x86_64 |
| --- | ---: | ---: |
| empty | +4.16% [-10.58, +21.43] | +9.09% [+3.40, +11.06] |
| one | +8.96% [+4.24, +17.05] | +3.26% [-1.02, +5.21] |
| short | -0.03% [-9.06, +4.37] | +0.57% [-1.26, +2.98] |
| boundaries | +48.80% [+44.96, +49.85] | +59.36% [+58.50, +59.70] |
| ascending | +45.98% [+44.74, +48.93] | +53.66% [+53.23, +54.09] |
| mixed | +5.87% [+1.94, +7.83] | +8.68% [+6.47, +9.94] |
| outlier | +0.11% [-5.28, +3.24] | +0.07% [-1.99, +0.83] |

An additional size sweep validated byte counts for 16 B through 64 KiB payloads, direct and buffered delivery, forced formatting and short writes interleaved with large messages. Each configuration ran in 11 alternating pairs per architecture. The 8 KiB message with a 1 KiB case buffer and with no case buffer yielded the following elapsed savings.

- arm64 measured +12.35% [+4.25, +18.83] and +12.14% [+6.71, +19.69], respectively.
- Rosetta measured +6.95% [+5.66, +10.71] and +8.66% [+4.25, +12.46], respectively.

To check the gains from the preceding round directly, the final header also ran against `1c182ef8` in 15 alternating pairs per architecture. Both versions used the current probe source with 50 repetitions per process.

| Workload | arm64 | Rosetta x86_64 |
| --- | ---: | ---: |
| `verbose` | +40.6% | +36.1% |
| `case-headers` | +29.8% | +26.8% |
| `list` | +26.2% | +34.0% |
| `list-long` | +66.9% | +72.0% |
| `byte-diagnostics` | +54.4% | +50.1% |
| `nested` | +9.8% | +7.5% |
| `empty-mock` | +14.5% | +19.2% |

Scratch buffers retained across messages saved additional time on some large buffered writes but retained memory per collector and slowed other delivery modes. Adjusting only the original string growth policy produced mixed results. Replacing the byte count with an end pointer gave -0.94% and -3.19% in the two link orders. Wider search groups and alternative reductions also slowed early, short or arm64 searches. The accepted changes preserve the original short-search group size and release message payload storage at emission.

The lazy stream and its streambuf share a single lifetime. Keeping two independently engaged optionals or managing the buffer lifetime manually gave little consistent additional throughput. CLI parsing shares error formatting across numeric types and checks the two leading bytes of an option directly. Sharing error formatting reduced the text section of the minimal Mach-O consumer by more than 1 KiB in the listing prototype. Tests cover empty numeric arguments, a value starting with two hyphens and a single-hyphen filter.

Across 21 fresh-process pairs of 100,000 CLI parses, a filter with numeric options saved 3.44% on arm64 and 7.42% under Rosetta. A multi-tag Rosetta sample took 1.55% longer. A separate 51-pair repeat gave -0.16% paired savings with a 95% interval of [-1.88, +1.73] percent.

The single header grew from 97,931 to 101,293 bytes. A separate 15-pair compile-and-link measurement covered two consumer programs.

- The 180-distinct-assertion consumer took 1912.8 / 1862.3 ms and measured 286,264 / 261,944 executable bytes (before / after).
- The single-assertion consumer took 820.2 / 836.0 ms and measured 136,512 / 136,648 executable bytes (before / after).

The median paired compile-and-link savings were +1.13% for the larger consumer and -1.18% for the smallest. A second 15-sample build comparison measured -0.58% for the smallest consumer with an interval of [-1.59, +2.20] percent. Moving timing snapshots or changing the CLI error helper offered between -0.42% and +0.15% median paired savings against the selected implementation. All three intervals included zero, so those alternatives were left out.

All 16 CTest cases passed in arm64 C++17 Release, arm64 C++20 Release, ASan/UBSan, TSan and Rosetta x86_64 C++17 Release. The concurrency, output and performance tests each passed ten further consecutive TSan runs. These measurements cover this Mac and the tested workloads. Linux, Windows and native Intel were outside the test matrix.

Final header SHA-256 `cec6d890cdefc2d8ffd5fdaab89ed72be4fb39bf8eb3f92bac62ac8e0ea0e663`.

## Output, nested subcases and mock history

This round started from the previously optimized working header (SHA-256 `1c182ef813fde776c695d78c349b2d87e8c132bcf5dbca4afdc270804985ffc9`). The final header is `d92bd20c7855a0787e9eb40952d3c2795663dfef0685f14a269db71ab85545d4`. Both executables used the same benchmark source, AppleClang 17, C++17 and `-O3 -DNDEBUG` on an Apple M4 Max. Each of 24 workloads ran in alternating pairs after warmup. Native arm64 used 15 pairs with 60 repetitions per sample. Rosetta x86_64 used nine pairs with 32 repetitions. List probes repeat the complete listing and validate its byte count. Other probes validate their assertion counts. Times are process medians. Savings are medians of adjacent before/after pairs.

| Workload | arm64 before (ms) | arm64 after (ms) | arm64 saving | Rosetta saving |
| --- | ---: | ---: | ---: | ---: |
| Byte and boolean failure diagnostics | 6.065 | 2.934 | +50.0% | +44.7% |
| Verbose successful assertions | 186.560 | 120.674 | +35.1% | +35.5% |
| Short cases with repetition banners | 36.924 | 26.597 | +28.0% | +24.6% |
| Listing short names | 6.227 | 4.469 | +28.4% | +32.7% |
| Listing 511-byte names | 14.406 | 12.555 | +12.5% | +10.3% |
| Six levels of nested subcases | 1.591 | 1.444 | +8.9% | +5.2% |
| Recording argument-free mock calls | 84.802 | 83.544 | +0.4% | +3.8% |

Short lines keep their fixed prefix length when the color setting selects a spelling. Long lines reserve the complete message size. Nested discovery reserves space for the parent path and the new leaf together. Byte diagnostics preserve character spelling, including NUL, and boolean diagnostics use the active formatting facet outside the classic locale. An argument-free mock keeps a recorded count and materializes empty tuples when a caller requests a snapshot. The allocation test checks 10,000 recorded calls with zero heap allocations during recording. The separate state model checks limits, disabling, resetting and snapshot size.

A 25-pair follow-up measured verbose assertions (+36.65% / +34.72%), output across cases (+0.42% / +0.38%), small-buffer output (+3.41% / -0.67%), parameterized execution (-1.66% / -0.35%) and single-pass filtering (+1.36% / +0.16%). Figures give arm64 / Rosetta median paired savings. The initial filter sample gave -4.86% / -7.70%. A separate 31-pair probe ran the full selection, execution and summary 200 times per process and obtained +0.74% / +0.26%. Cache state, OS scheduling and translation affect short samples. The benchmark installs a sink callback that counts output bytes.

Alternative parameter-name builders saved time on long labels but slowed some short labels in batches of 32,768. Alternative buffered-message layouts and recycling changes showed mixed results. The final header retained the existing parameter-name builder and general output buffering. It grew from 95,601 to 97,931 bytes. A minimal consumer compiled and linked in 991 / 988 ms and its executable measured 136,080 / 136,496 bytes (before / after, 11 alternating compile/link pairs).

A second comparison built the same 24 probes against Git revision `4ea1e83`. The arm64 median paired savings were 75.0% for mixed-sign sequence equality, 65.4% for verbose assertions and 36.2% for failed integer checks. Separate-process samples also recorded losses of 15.2% for mixed-sign membership, 9.0% for buffered output and 4.8% for small-buffer output. A follow-up linked the two headers in separate namespaces in one arm64 process, requested user-initiated thread QoS, alternated order for 35 measured pairs and recorded elapsed and thread CPU time. On those three workloads the paired elapsed savings were +0.3%, +4.5% and +0.6%. The message proxy and low-level buffer implementation were byte-identical across both revisions.

Against the start of this round, the same-process paired elapsed savings were -0.25% for quiet assertions, +0.10% for mixed-sign membership, +3.07% for buffered output, +2.55% for small-buffer output and -2.62% for formatted output. The separate 25-pair arm64 output comparison gave -1.89% for buffered and +0.24% for formatted output. Differences of this size depended on measurement conditions. A final experiment coalesced fixed summary text and saved 0.009–0.038 µs per complete zero- or one-case invocation across the two architectures. It was left out.

All 16 tests passed in each of arm64 C++17, C++20, ASan/UBSan, TSan and x86_64 C++17 Release. The concurrency, output and performance suites each passed ten additional TSan runs. These measurements cover macOS arm64 and Rosetta. Linux, Windows and native Intel hardware were outside the validation set.

## Follow-up against `4ea1e83`

Apple M4 Max, macOS, AppleClang 17, C++17 Release. Each binary used the same probe source and compiler flags. The arm64 measurements used 21 alternating pairs and 80 repetitions per process. The x86_64 binaries ran under Rosetta with 11 pairs and 40 repetitions. Warmups were excluded. Each pair compares a baseline run with its adjacent candidate run. Positive savings mean less elapsed time.

| Workload | arm64 before (ms) | arm64 after (ms) | Median paired saving, arm64 | Median paired saving, Rosetta |
| --- | ---: | ---: | ---: | ---: |
| Quiet assertions | 30.463 | 30.456 | -0.1% | +2.0% |
| Verbose successful assertions | 503.357 | 268.611 | +45.8% | +37.6% |
| Parameterized execution | 2.216 | 2.075 | +5.8% | +0.0% |
| Unfiltered serial cases | 17.366 | 16.886 | +2.7% | -0.3% |
| Four-worker scheduling | 47.067 | 36.475 | +6.3% | +2.4% |
| Filtered serial scheduling | 16.942 | 16.309 | +3.9% | +7.2% |
| Short cases with deadlines | 25.856 | 25.136 | +2.8% | +8.4% |
| Sparse name filter | 0.194 | 0.175 | +10.5% | +2.4% |
| Output across cases | 107.062 | 108.062 | -1.7% | -1.6% |
| Buffered output | 113.803 | 114.759 | -1.5% | -0.9% |
| 1 KiB buffer | 139.598 | 138.103 | +2.1% | +0.0% |
| 8 KiB formatted messages | 132.848 | 131.333 | -1.1% | +1.1% |
| Subcase replay | 90.049 | 85.734 | +4.2% | +2.6% |
| Same-type sequence equality | 12.056 | 12.105 | -1.1% | -0.3% |
| Mixed-sign sequence equality | 68.626 | 16.165 | +76.4% | +77.6% |
| Mixed-sign membership | 6.881 | 7.098 | +0.3% | +0.3% |
| Same-type membership | 49.977 | 49.324 | -0.6% | -1.1% |
| Failed integer checks | 6.491 | 4.136 | +36.1% | +32.3% |

The `params` registration timer covers constructing 512 named cases, including the parameter snapshot, before `run()`. Its arm64 median changed from 55.4 to 48.2 µs. Peak RSS differences between arm64 process medians ranged from -0.016 to +0.016 MiB. The header grew from 91,752 to 95,601 bytes. The minimal consumer compiled and linked in 964 and 967 ms (11 alternating pairs). Its executable sizes were 135,904 and 136,080 bytes.

An additional arm64 run used 31 pairs and 100 repetitions for workloads with small or variable differences. Same-type sequence equality took 16.072 ms before and 16.059 ms after. A separate 61-pair comparison invoked both sequence helpers on the same allocated inputs in one process and measured 13.085 and 13.686 ms across the two sets of samples, with a median paired saving of -0.08%. The additional run's median paired savings were +1.08% for buffered text, -0.11% for formatted output, -0.99% for output across short cases and -1.58% for quiet assertions.

The mixed-sequence comparison groups built-in integer comparisons and rescans the first differing group for the diagnostic. Short assertion lines use a stack buffer, and classic-locale integer diagnostics spell both operands in one buffer. Parameter registration appends the index suffix in one operation. The runner moves the caller's route into its restoration guard and initializes the case route before the first user callback. Registry filtering reads the folded pattern's data and length once per scan. Single-byte filters scan for accepted bytes directly. Repeated windows ending in the same absent byte advance by the known skip distance. A separate listing probe checked 8,192 names with five pattern lengths and four distributions, including repeated bytes, absent patterns and dense matches. The output byte counts agreed in all 20 combinations on both architectures.

Follow-up trials varied lookup group widths, tested early and late hits, and measured sizes from empty to 8,192 elements. Some long scans were faster but early hits or shorter inputs got slower, including under Rosetta. The final header retains the existing membership algorithms. Splitting the output flush path and pre-filling the unfiltered index queue also gave no consistent improvement.

All 16 CTest cases passed in arm64 C++17 Release, C++20 Release, ASan/UBSan, TSan and the x86_64 C++17 build. The concurrency, output and performance regression executables each passed ten consecutive TSan runs. Both installed-package layouts were also exercised under Rosetta. Linux, Windows and native Intel hardware were outside this measurement set.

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
