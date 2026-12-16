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
