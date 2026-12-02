# libmorsedec release notes

## 0.3.2

- Reduce FFT noise bandwidth adaptively for weak signals, and use calibrated
  center-bin evidence when a coherent weak tone is tracked.
- On a synthetic Gaussian-noise sweep, mean character error at 25 WPM and
  −10 dB was 18.7% across 12 recordings. Eight of twelve recordings had at most
  20% character error. The sweep uses three messages and four seeds; see the
  [full sweep report](docs/benchmarks/wfst-weak-snr-0.3.2.md).
- The adaptive decoder used 0.3–0.8% more CPU on four ordinary workloads and
  11–18% less on two −10 dB workloads in paired measurements.

The public API and shared-library ABI 2 are compatible with 0.3.1.

## 0.3.1

- Preserve short tonal marks while the carrier detector is locking on. Use
  early timing evidence to seed a different sending speed and replay buffered
  observations when it differs substantially from the default.
- Use pause timing to preserve spacing between adjacent digits.
- Reduce decoder CPU work with direct ranking for small candidate lists,
  cheaper diversity scans, and cached comparisons of timing histories.
- In a synthetic Gaussian-noise sweep, 44 of 48 unclipped 20 WPM recordings
  at −5 dB had at most 5% character errors. SNR uses key-down tone power
  relative to noise in a 2.5 kHz bandwidth.

The public API and shared-library ABI 2 are compatible with 0.3.0.

## 0.3.0

### Live decoding

- The decoder shows provisional characters while it learns sending speed and
  resolves competing interpretations. In clean generated `CQ DE TEST` at 16–24
  WPM, characters appeared 410–500 ms after their last tone at both 8 and 48 kHz.
  Weak signals and a mismatch in initial sending speed can take longer.
- The audio and I/Q stdin tools offer an ncurses terminal view with `-T`.
  JSON Lines output with `-j` carries full channel snapshots, including
  revisions and removals. Replace the previous text for that channel when
  consuming a snapshot.

### Decoder and build changes

- The streaming decoder uses a weighted finite-state transducer and a bounded
  character lattice to rescore competing interpretations with word context.
- Channel processing can use a persistent worker pool. CLI tools accept
  `-p N` to set the thread budget, including the calling thread.
- Portable SIMD accelerates the FFT frontend, band processing, and parts of
  decoder search. The required FFTW dependency is single-precision `fftw3f`.
- The live tools support MSYS2 MINGW64. The library can also be built with
  parallel processing or command-line tools disabled.

### Upgrading from 0.2.0

- Rebuild applications against the new header and shared-library ABI 2. Public
  floating-point parameters, results, and struct fields now use `float`.
  Update FFI bindings and supply normalized PCM as binary32 when using
  `md_process()` or `md_process_iq()`. The signed 16-bit entry points still
  take 16-bit samples.
- `md_get_text()` includes provisional characters during streaming. For a
  persistent transcript, use `md_get_characters()` and skip records with
  `word_type == MORSEDEC_WORD_PROVISIONAL`. Collect finalized snapshots
  after `md_flush()`.
