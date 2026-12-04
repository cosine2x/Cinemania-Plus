# Cinemania Plus 1.2.0

- Large exports split into independently playable MP4s around 4 GB (3840 MiB
  target). The first part keeps the chosen name; extra parts use `.part002.mp4`,
  `.part003.mp4`, and so on.
- Completed parts survive cancellation or failure. When audio capture hasn't
  finished, completed video-only recovery parts are preserved until their
  replacements with audio are published. The active unfinished part can
  still be lost.
- `progress_log.txt` beside the export reports timestamps, encoder, progress,
  completed parts, and the final result.
- MP4 finalization now counts FFmpeg's file reads as progress during
  `faststart`. A stalled encoder still times out.

`CINEMANIA_SPLIT_MIB` controls the target part size; set it to `0` for one MP4.
Existing output files are not overwritten. NVIDIA NVENC and the x264
fallback remain available. No change to the bundled FFmpeg is required.

For TrackMania United Forever 2.12.0. Based on [Cinemania by mediocre-q](https://github.com/mediocre-q/Cinemania).
