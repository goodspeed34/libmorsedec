# libmorsedec 0.3.0

## Live decoding

- The decoder shows provisional characters while it learns sending speed and
  resolves competing interpretations. In clean generated `CQ DE TEST` at 16–24
  WPM, characters appeared 410–500 ms after their last tone at both 8 and 48 kHz.
  Weak signals and a mismatch in initial sending speed can take longer.
- The audio and I/Q stdin tools offer an ncurses terminal view with `-T`.
  JSON Lines output with `-j` carries full channel snapshots, including
  revisions and removals. Replace the previous text for that channel when
  consuming a snapshot.

## Decoder and build changes

- The streaming decoder uses a weighted finite-state transducer and a bounded
  character lattice to rescore competing interpretations with word context.
- Channel processing can use a persistent worker pool. CLI tools accept
  `-p N` to set the thread budget, including the calling thread.
- Portable SIMD accelerates the FFT frontend, band processing, and parts of
  decoder search. The required FFTW dependency is single-precision `fftw3f`.
- The live tools support MSYS2 MINGW64. The library can also be built with
  parallel processing or command-line tools disabled.

## Upgrading from 0.2.0

- Rebuild applications against the new header and shared-library ABI 2. Public
  floating-point parameters, results, and struct fields now use `float`.
  Update FFI bindings and supply normalized PCM as binary32 when using
  `md_process()` or `md_process_iq()`. The signed 16-bit entry points still
  take 16-bit samples.
- `md_get_text()` includes provisional characters during streaming. For a
  persistent transcript, use `md_get_characters()` and skip records with
  `word_type == MORSEDEC_WORD_PROVISIONAL`. Collect finalized snapshots
  after `md_flush()`.
