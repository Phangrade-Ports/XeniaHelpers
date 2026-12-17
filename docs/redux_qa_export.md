# XeniaRedux data export (`--qa_export`)

Records a run as files in the `phangrade.emu_export.v1` layout. Without `--qa_export` nothing is
hooked, and each hook site costs one null or empty check.

A recording run has no window, uses the `nop` audio system and turns Discord presence off. Give it
`--replay_input` if it needs button presses.

```
xenia_canary --qa_export=out --qa_vblanks=600 --qa_png_every=60 --qa_draws --qa_audio --storage_root=out\storage "title.iso"
```

`--qa-export=out` and the other hyphenated spellings work too.

| Flag | What it does | Files |
| --- | --- | --- |
| `--qa_export=<dir>` | Turns recording on | `manifest.json`, `meta.json` |
| `--qa_vblanks=<N>` (`--qa_max_frames`) | Ends the run after N vblanks | |
| `--qa_png_every=<N>` | The picture every N vblanks | `frames/frame_XXXXXX.png` |
| `--qa_draws` | One line per draw | `draws.jsonl` |
| `--qa_ram_deltas` | 4 KB page hashes every vblank | `ram_deltas.jsonl`, `ram4k_pages.bin`, `vblank_digests.jsonl` |
| `--qa_audio` | Audio as 48 kHz stereo | `audio.pcm`, `audio.wav`, `audio.json`, `vblank_digests.jsonl` |
| `--qa_pass_dump_frame=<N>` | Every render pass of one frame | `passes/frame_XXXXXX/passes.json`, `pass_XX.png` |

The folder's own earlier export is removed at the start. `complete` in the manifest stays `false` if
the run was stopped from outside. Always name a new or empty folder.

## What the numbers mean

- **vblank** counts from 1. A draw carries the vblank it was issued during. `n` restarts each vblank.
- **Draws** have the primitive, vertex count, render target, viewport, scissor, blend, depth,
  shader hashes and bound textures (SHA-256 of the base level). `bbox_px` and `nan_inf` come from
  running the vertex shader on the CPU for up to 256 vertices; `ext.bbox_valid` is `false` where
  that could not be done (tessellation, unsupported shader instructions).
- **Passes** change with the render target set, its format, pitch, MSAA or blend class, and at each
  resolve. The picture is the colour (or depth) surface read from eDRAM when the pass ends, and
  `changed_pixels` compares it with the pass's start. Passes need the Direct3D 12 backend without
  resolution scaling.
- **Memory** is one region of guest virtual addresses 0x00000000-0xBFFFFFFF. Physical memory appears
  once, at 0xA0000000. A full baseline is written first and every 600 vblanks, changes otherwise.
- **Runs are not deterministic.** The CPU and GPU are threaded, so two runs of the same input can
  differ. `manifest.json` says so under `determinism`.

Recording memory hashes and draws makes the run much slower than play, and the files are large: a
line of `draws.jsonl` is over 1 KB, so a few minutes of a 3D scene is about a gigabyte.

## Replaying a port's snapshot (`--qa_load_snapshot`)

Replays the GPU trace inside a `QASNAP01` snapshot (console 4, tier 2) through the Direct3D 12
backend and records it with the same files as above. No title runs: there are no guest CPU threads,
no window, no configuration file and no input.

```
xenia_canary --qa-load-snapshot frame.qasnap --qa-export-dir out --qa-pass-dump-frame 1 --log_file=out.log
```

| Flag | What it does |
| --- | --- |
| `--qa-load-snapshot <file>` | The snapshot to replay |
| `--qa-export-dir <dir>` | Where to write. Needed |
| `--qa-step-frames <K>` | Replays K frames; the snapshot's `frame_span` if not given |
| `--qa-pass-dump-frame <F>` | The frame whose render passes are dumped; the last one if not given |
| `--qa-rtc-seed <R>` | Recorded in `meta.json`; the snapshot's if not given |

`--qa-headless`, `--qa-start-paused`, `--qa-export <kinds>`, `--qa-capture-vblanks 1-K`,
`--qa-vblanks 1-K`, `--qa-input <tape>` and a disc path are accepted, so that the command line can be
the one given to other helpers.

A frame is one swap in the trace, numbered 1 to K; `snapshot_base_vblank` in `meta.json` is the
snapshot's `base_vblank`. Written: `meta.json`, `manifest.json`, `vblank_digests.jsonl` (a hash of
each frame's picture and its draw count), `draws.jsonl`, `bones_or_verts.bin` (`PGEOM001`),
`frames/` and `passes/`.

The snapshot needs a `META` chunk (JSON with `base_vblank`) and one `FIFO` chunk (`sub_version` 1)
holding a Xenia `.xtr` trace. Other chunks are ignored: what the trace does not carry is not
restored. The trace is checked in full before it is played, and written to `qa_replay.tmp.xtr` in
the export folder while it plays, beside a temporary settings folder, so that nothing outside the export folder (and `--log_file`) is read or written.

| Exit code | Meaning |
| --- | --- |
| 0 | Every frame was replayed and recorded |
| 1 | Replayed, but something could not be recorded (see `manifest.json`) |
| 2 | The snapshot or the command line was rejected; nothing was written |
| 3 | The replay crashed or did not finish |
| 4 | The graphics system could not be set up |

## Accuracy settings

Snapshot replay and recording force the accurate GPU settings: `render_target_path_d3d12=rov` (unless named on the command line), `depth_float24_round`, `depth_float24_convert_in_pixel_shader`, no asynchronous shader compilation, `occlusion_query=strict` with full counters, and the Xenos sample positions. Pixels can differ from the default RTV path by a few levels (up to 74 of 255 on one tested scene); `--render_target_path_d3d12=rtv` gives the old picture.
