# Weak-signal sensitivity, v0.3.2

Measured on 2026-12-02 with the v0.3.2 release build held fixed. The sweep
covers 26 integer speeds (15–40 WPM), 14 SNR values (+3, 0, −1 through
−12 dB), three QSO messages and four noise seeds: 4,368 headroom cases.
Generated timing is clean; these results do not test fading, interference or
independently recorded radio audio.

## 25 WPM at −10 dB

Mean per-recording CER was **18.71%** and pooled CER was
**17.59%** (95 edits over
540 reference characters). 8 of 12 recordings
had at most 20% CER. None had zero errors. There was no PCM clipping.

The mean meets the 20% target for this test cell. Four individual recordings
exceeded 20%, so this small synthetic sample is not a per-recording guarantee.

| SNR | Mean CER | Pooled CER | Exact recordings |
| ---: | ---: | ---: | ---: |
| 3 dB | 0.00% | 0.00% | 12/12 |
| 0 dB | 0.00% | 0.00% | 12/12 |
| -1 dB | 0.17% | 0.19% | 11/12 |
| -2 dB | 0.50% | 0.56% | 9/12 |
| -3 dB | 0.33% | 0.37% | 10/12 |
| -4 dB | 1.46% | 1.48% | 7/12 |
| -5 dB | 2.98% | 2.59% | 4/12 |
| -6 dB | 6.03% | 4.44% | 3/12 |
| -7 dB | 6.98% | 7.04% | 0/12 |
| -8 dB | 9.50% | 9.44% | 0/12 |
| -9 dB | 10.57% | 10.00% | 1/12 |
| -10 dB | 18.71% | 17.59% | 0/12 |
| -11 dB | 28.53% | 29.63% | 0/12 |
| -12 dB | 48.51% | 49.26% | 0/12 |

## Sustained mean-CER thresholds

A threshold is the lowest tested SNR where the mean CER and every higher
tested SNR also pass the stated limit. Values are measured grid points,
without interpolation.

| WPM | ≤1% CER | ≤5% CER | ≤10% CER |
| ---: | ---: | ---: | ---: |
| 15 | -4 dB | -6 dB | -10 dB |
| 16 | -4 dB | -7 dB | -9 dB |
| 17 | -3 dB | -6 dB | -9 dB |
| 18 | -4 dB | -6 dB | -6 dB |
| 19 | -5 dB | -6 dB | -9 dB |
| 20 | -4 dB | -6 dB | -10 dB |
| 21 | -4 dB | -6 dB | -9 dB |
| 22 | -3 dB | -5 dB | -6 dB |
| 23 | -5 dB | -5 dB | -6 dB |
| 24 | -3 dB | -5 dB | -6 dB |
| 25 | -3 dB | -5 dB | -8 dB |
| 26 | -3 dB | -5 dB | -7 dB |
| 27 | -3 dB | -5 dB | -6 dB |
| 28 | -3 dB | -5 dB | -6 dB |
| 29 | -4 dB | -5 dB | -6 dB |
| 30 | -3 dB | -5 dB | -7 dB |
| 31 | -2 dB | -5 dB | -7 dB |
| 32 | -1 dB | -4 dB | -5 dB |
| 33 | -3 dB | -3 dB | -5 dB |
| 34 | -1 dB | -4 dB | -5 dB |
| 35 | -2 dB | -4 dB | -5 dB |
| 36 | -2 dB | -4 dB | -5 dB |
| 37 | -3 dB | -4 dB | -4 dB |
| 38 | -1 dB | -2 dB | -3 dB |
| 39 | 0 dB | -2 dB | -3 dB |
| 40 | 0 dB | -2 dB | -4 dB |

## Method

- 8 kHz, 16-bit mono audio generated from Vail cwgen at pitches from 550 to
  882 Hz. The headroom generator uses 0.03 tone amplitude to avoid the
  clipping seen with the stock 0.3 amplitude; signal and noise scale
  together, preserving nominal SNR.
- Nominal SNR is key-down tone power divided by Gaussian noise power in
  2.5 kHz, before PCM clipping. Noise seeds are paired across SNR levels.
- Default automatic channel selection, no expected text or frequency/WPM
  hints, four seconds of silence, then `md_flush()`. Final channel text is
  uppercased and whitespace-collapsed; punctuation, spaces and O/0 count.
- Each cell contains 12 cases: three fixed QSO messages and four seeds.
  Mean CER averages per-recording CER; pooled CER divides total edits by
  all reference characters. Empty decodes count as 100% CER.
- Vail generator revision:
  `ffb61d5bd7f010cedeb291e440c1781052c24c48`. Decoder executable and library hashes, all
  C source hashes, generator hashes, complete outputs, input hashes, edit
  counts and clipping counts are in the raw report.

## CPU measurements

Paired CPU runs showed 0.3–0.8% increases on four ordinary workloads and
11–18% reductions on two −10 dB workloads. The paired per-run samples are
[archived here](wfst-weak-snr-cpu-0.3.2.json.gz). Median CPU times were:

| Workload | Baseline | v0.3.2 | Change |
| --- | ---: | ---: | ---: |
| Clean 20 WPM | 105.714 ms | 106.525 ms | +0.77% |
| 0 dB, 20 WPM | 51.788 ms | 51.922 ms | +0.26% |
| Clean 39 WPM | 23.248 ms | 23.385 ms | +0.59% |
| Four carriers | 48.851 ms | 49.069 ms | +0.45% |
| −10 dB CQ, 25 WPM | 39.866 ms | 32.829 ms | −17.65% |
| −10 dB QSO, 25 WPM | 57.260 ms | 50.800 ms | −11.28% |

These are local measurements; the small positive differences should be read as
effectively unchanged performance. Baseline and v0.3.2 used the same paired
inputs and release optimization level.

## Raw data and reproduction

The [complete JSON report](wfst-weak-snr-0.3.2.json.gz) includes all 4,368
decoded cases and integrity hashes. To reproduce, use the commands in the
[SNR sensitivity measurement guide](../../benchmarks/README.md#snr-sensitivity-measurement),
pin the Vail generator to the revision above, and build the current
release library and `benchmarks/decode.c` adapter. The report was produced
with the release build options: `buildtype=release`, optimization 3,
`parallel=enabled`.
