# Synthetic MVC structural fixtures

Hand-authored minimal MVC bitstreams that pin edge264-mvc's handling of MVC
NAL-ordering edge cases the published ITU conformance vectors do not cover.
Run by `make check` through the same harness as the rest of the conformance
suite (`tests/conformance_check.c`), single-threaded and multithreaded.

Unlike `../mvc/` (official JVT vectors), these are **not** ITU material: each
is generated from its committed `.yaml` source with `tests/gen_avc.py`. The ITU
MVC area ships no reference YUV and FFmpeg cannot decode the dependent view, so
there is no external file to anchor against - but the expected output is still
**derived independently of the decoder**, not taken on trust (see *Ground truth*
below). On top of the per-view hash and exact frame count, the harness asserts
on every run that each stereo pair is POC-paired (`Poc == Poc_mvc`) and that
frames come out in non-decreasing `DisplayPoc` order.

All streams are 1x1-macroblock, Stereo High (profile 128), CAVLC, two views.

## Ground truth

These fixtures do not bless "whatever the decoder emits". Every macroblock is
residual-free: the IDR macroblocks are I_NxN with all neighbours unavailable, so
H.264 8.3 infers DC intra prediction = `1 << (BitDepth-1)` = 128, and the later
macroblocks are zero-motion, no-residual P/B copies of those references. So the
correct decoded output is **every sample = 128**, for both views, in every
frame, by spec - knowable before running anything.

[`ground_truth.py`](ground_truth.py) recomputes the committed hashes from that
derivation alone (the same FNV-1a-128 the harness uses, over a `0x80` byte
stream of the right length) and checks them against `../manifest.txt`, with no
decoder involved. So the chain is closed end to end: `ground_truth.py` proves
the committed hash is the spec-correct output, and `make check` proves the
decoder reproduces that hash. Run it from the repo root:

    python3 tests/conformance/mvc-synthetic/ground_truth.py

## Fixtures

- **mvc_base** (2 frames) - one anchor IDR + one non-anchor access unit, in
  spec NAL order (base view before dependent view). The in-order reference for
  the reordering-invariance check below.

- **mvc_dep_before_base** (2 frames) - the same content as `mvc_base`, but in
  the IDR access unit the dependent view (NAL type 20) is placed *before* its
  base view (NAL type 5). Reordering NAL units within an access unit cannot
  change the decoded output, so a correct decoder must produce a stream
  byte-identical to `mvc_base` - the two carry the **same** committed hash, and
  `ground_truth.py` asserts that equality as an invariance, not a coincidence.
  This is *structural coverage*, not a fork differential: upstream edge264
  handles it identically (verified). It pins NAL-order-robust view association.

- **mvc_late_dependent** (4 frames) - the first two access units are base-only
  (no NAL type 20); the dependent view appears only from the third. A correct
  decoder emits the early frames as 2D (base alone) and the later ones as
  POC-paired stereo, in `DisplayPoc` order, without stalling on the 2D->stereo
  transition. This is a genuine **fork regression guard**: upstream edge264
  (5b8ba48) stalls after 2 frames on this transition (no forward progress),
  whereas the fork delivers all 4. It pins the fork's forward-progress /
  stereo-pairing fix for a changing view layout.

- **mvc_dependent_frame_num_gap** (12 frames) - a genuine **fork regression
  guard** for access-unit view pairing. Every non-anchor dependent view is
  non-reference, so the dependent view's `PrevRefFrameNum` never advances; the
  last access unit's reference dependent then carries a large `frame_num` gap,
  and the decoder infers gap-fill frames between the base and its dependent
  (8.2.5.2), so the dependent's FrameId lands several past `base + 1`. The two
  views still share a `FrameNum` and a POC. The last AU also has the lowest
  non-zero POC, so a *paced* consumer (drain only when the DPB reports full)
  force-bumps it while its dependent is not yet queued - exactly where the old
  decode-order "`base + 1`" pairing shortcut misresolved the pair. Pairing by the
  POC and the base view parsed next to the dependent view fixes it; without the fix
  the held, mispaired frames overflow
  the DPB and the decoder aborts. This fixture is flagged paced in the manifest
  (trailing `1`) and the harness runs paced fixtures in a forked child, so that
  abort is reported as a clean FAIL rather than dumping core. Unlike the JVT MVC
  vectors and the other fixtures here, the bug needs DPB pressure, which no
  published vector and no aggressive-drain test reproduces. Profile 128, level
  3.0, `gaps_in_frame_num_value_allowed_flag = 1`.

- **mvc_same_poc_pairing** (320 frames) - a **fork regression guard** for the
  *primary* dependent-view pairing scan in `get_frame`. Structurally derived
  from a real 3D-Blu-ray menu clip - **headers only, all-128, no picture data**: many
  short IDR sequences with a 4-bit POC lsb (`log2_max_pic_order_cnt_lsb = 4`) make
  frames of different sequences share a full POC while carrying different `frame_num`,
  so `get_frame_queue[1]` holds two same-POC dependent views at once. A small
  `max_dec_frame_buffering = 4` force-bumps a base under a *paced* consumer while its
  same-POC dependent is still queued; the pre-fix scan matched on POC **alone** and
  paired the base with the wrong same-POC dependent, stranding frames until the DPB
  overflows and the decoder aborts. Matching on the POC and the base view parsed next
  to the dependent view - as the hold/bump scans do - fixes it. Under multithreading the same mispair swaps two frames'
  dependent halves non-deterministically; the paced DPB overflow is the deterministic,
  all-128-detectable manifestation guarded here. Flagged paced in the manifest.
  Profile 128, level 4.1, `max_num_reorder_frames = 1`, `max_dec_frame_buffering = 4`.
  It doubly guards the exported **display-order key**: the same short-sequence
  4-bit-POC-lsb layout makes two successive output pictures share a raw POC, so the
  pre-fix `edge264mvc_unwrap_output_poc` (which advanced its running base only on a
  strict POC *decrease*) emitted an equal DisplayPoc - a plateau the harness now
  rejects for stereo (strict `<=` in `account_frame`), pinning the
  strictly-monotonic-DisplayPoc fix on a real-3D-Blu-ray-derived layout.
  Its `.yaml` is produced by `tests/gen_same_poc_stream.py` (the embedded per-frame
  header structure is technical decode metadata, not picture content).

- **mvc_interview_reflist** (2 frames) - a **correctness guard**, and the only
  fixture here that is not all-128: the base view is 128 and the dependent IDR is
  192 (an `I_PCM` macroblock). The second dependent access unit is a
  `B_L1_16x16`, zero-motion, no-residual copy of `RefPicList1[0]`, and the slice
  has exactly one temporal reference, so `RefPicList0 == RefPicList1 = [depIDR]`
  after temporal init. Per H.8.2.1 the inter-view reference is appended *after*
  the 8.2.4.2.3 "RefPicList1 identical to RefPicList0 -> switch the first two"
  step; on a single-entry list that switch does not fire, so `RefPicList1[0]`
  stays the temporal reference and the dependent frame decodes to 192. A decoder
  that appends the inter-view reference *before* the switch makes the list length
  2, fires the switch, and wrongly promotes the co-AU base view (128) to
  `RefPicList1[0]` - so the dependent frame decodes to 128, the wrong eye. The
  spec-correct dependent output (192, 192) is pinned in `ground_truth.py`. This is
  inert on every real 3D-Blu-ray and the whole JVT MVC set (all use hierarchical B
  with two temporal references, where the switch does not fire); the single-ref
  shape is what exposes it. Its `.yaml` is produced by
  `tests/gen_interview_reflist_stream.py`.

- **mvc_mmco5_absent_view** (6 frames) - taken from edge264's tests
  (`mvc-mmco5-absent-view.264` and its `.yaml`, generated with edge264's `gen_avc.py`,
  which supports more syntax than ours). The base view of the third access unit carries
  `memory_management_control_operation` 5, its dependent view none, and the fifth access
  unit has no dependent view. A memory_management_control_operation 5 resets the picture
  order count of its picture, so the dependent view of that access unit, which keeps its
  own, no longer had the POC of its base view and came out alone; and since marking is
  per view (H.7.4.3.3), the dependent views after it still predicted from the
  references from before the reset. A base view with MMCO5 now takes the dependent view
  of its access unit along: its references are cleared and its POC reset as well. The
  dependent view of the sixth access unit has a `frame_num` gap and no reference of its
  own left, so the frame inferred for the gap was mid-grey, which it and the next one
  copied; it now takes the base view, the inter-view reference, as `conceal_frame`
  does, so they come out with the luma of the base view. The hashes are the decoder's
  output (no reference decoder handles the absent view alike).
- **mvc_mmco5_pairing** (3 frames) - **path coverage** for MMCO5
  (`memory_management_control_operation == 5`, the reference-marking reset) in the MVC
  path. The third access unit issues an MMCO5 in *both* views; the fixture confirms the
  decoder handles a mid-stream marking reset in a stereo stream without stalling and
  keeps the two views POC-paired (`Poc == Poc_mvc`) and in display order across it - no
  published JVT MVC vector and no other synthetic fixture drives MMCO5 in the MVC path.
  All-128 (residual-free DC/zero-MV), so it exercises the per-view MMCO5 branch of
  `parse_dec_ref_pic_marking` (the `LongTermFrameIdx` reset that must stay view-scoped)
  but does **not** distinguish that view-scoping by pixels: the cross-view
  `LongTermFrameIdx` clobber is only observable with base-view long-term references
  (MMCO 3/6), which this fixture deliberately omits. It is committed regression coverage
  for the MMCO5 x MVC interaction, not a fail-first guard for the view-mask fix itself.

- **mvc_display_ordering** (8 frames) - a **fork regression guard** for the base-view
  display-order fix from issue #2. Two IDR sequences code the base view with decode order
  != display order (POCs decoded 0, 2, 6, 4, `max_num_reorder_frames = 1`), so a
  higher-POC picture is decoded and its dependent queued before a lower-POC one. The
  removed `catch_up_orphaned_bases` reverse-pairing pass stamped such a base's display
  rank at queue time, in decode rather than display order, swapping output positions 3
  and 4; output is now strictly base-driven (`bump_frame` never queues a dependent ahead
  of its base) and emits 0, 2, 4, 6. Unlike the other synthetic fixtures this one is
  **not** all-128: each picture carries a distinct flat I_PCM luma (per POC), so the
  reorder is visible in the base-view hash - the pre-fix (`catch_up_orphaned_bases`)
  decoder fails it on the base hash, and it matches FFmpeg's base-view order.
  `mvc_display_ordering.yaml` is produced by `tests/gen_mvc_ordering.py`.

- **mvc_idr_leading** (8 frames) - a **fork regression guard** for the output order at an
  IDR picture followed by pictures displayed before it, as GOPs of Blu-ray and camcorder
  video have them: the second IDR picture (POC 4) is followed by two pictures with POCs 0
  and 2, while the dependent view of the picture before it still waits for output, with
  `max_num_reorder_frames = 1`. Counting that dependent view against the reorder limit of
  the base view bumped the IDR picture as soon as it was parsed, so it came out before the
  two pictures displayed ahead of it; the reorder limit now counts the pictures of one
  view. Like `mvc_display_ordering` each picture carries a flat I_PCM luma per POC, so
  the order shows in both hashes, which fail on the unfixed decoder, and the base view
  order matches FFmpeg's. `mvc_idr_leading.yaml` is produced by
  `tests/gen_mvc_ordering.py` with the argument `idr-leading`.

- **mvc_eos_display_order** (4 frames) - a **fork regression guard** for the display
  order across an end of sequence: two coded video sequences of an IDR and a P access
  unit each, separated by an end of sequence NAL unit, with the parameter sets sent
  before each sequence. The picture order counts restart at the second IDR access unit;
  the display order of the output must keep increasing, as it does across an IDR picture
  without an end of sequence. The end of sequence reset the counter the display order is
  derived from, so it started again at 0 and the harness reports an order error. Every
  view component is one I_PCM macroblock of a single value, so `ground_truth.py` derives
  both hashes. Produced by `tests/gen_mvc_end_of_sequence.py` with the argument `resend`.

- **mvc_eos_parameter_sets** (4 frames) - a **fork regression guard** for the parameter
  sets across an end of sequence: the same two sequences as `mvc_eos_display_order`, with
  the SPS, the subset SPS and both PPSs sent only before the first one. An end of sequence
  specifies no decoding process (7.4.2.5), and a parameter set stays stored until one with
  the same id replaces it (7.4.1.2.1), so the second sequence decodes with them, as FFmpeg
  does for the base view. The decoder discarded the parameter sets at the end of sequence
  and rejected the second sequence as corrupt, so only 2 of the 4 frames came out. Same
  content as `mvc_eos_display_order`, hence the same hashes. Produced by
  `tests/gen_mvc_end_of_sequence.py` with the argument `stored`.

- **mvc_2d_then_3d** (6 frames, 3 stereo), **mvc_nonref_dependent** (4 stereo) and
  **mvc_dependent_gap** (4 stereo) - **fork regression guards** for the pairing of
  the views of an access unit whose `frame_num` values differ, which 7.4.3 allows,
  as it constrains `frame_num` per view (H.7.4.3); only their POCs must match (H.8.1).
  `mvc_2d_then_3d` is a sequence of the base view alone, three reference pictures,
  then a stereo sequence of three access units, as a menu before a stereo movie: the
  base view counts its `frame_num` on across the IDR picture, the dependent view
  starts from 0. In `mvc_nonref_dependent` the dependent view codes non-reference
  pictures after its IDR picture, so its `frame_num` stays 1 while that of the base
  view goes on; in `mvc_dependent_gap` the dependent view skips a `frame_num` value.
  The pairing required equal `frame_num` values, so the dependent views were decoded
  but never output - from the first stereo access unit on in `mvc_2d_then_3d`. Every
  view component is one I_PCM macroblock of a single value, so `ground_truth.py`
  derives both hashes. Produced by `tests/gen_mvc_view_frame_num.py` with the
  fixture name as argument.

- **mvc_nonref_dependent_lost_slice** (4 stereo) - a **fork regression guard** for
  the concealment of a damaged dependent view from the base view of its access unit,
  when the two views carry different `frame_num` values: `mvc_nonref_dependent` with
  pictures of two macroblocks coded as two slices each, the second slice of the
  dependent view of the third access unit missing. The concealment looked for the
  base view with an equal `frame_num`, found none, and filled the macroblock with
  zero samples; it now takes the base view `same_access_unit` pairs with, so the
  macroblock carries the samples of the base view. `ground_truth.py` derives both
  hashes from the per-macroblock values. Produced by `tests/gen_mvc_view_frame_num.py`
  with the fixture name as argument.

- **mvc_2d_then_3d_long** (23 frames, 3 stereo), **mvc_2d_then_3d_poc1** and
  **mvc_2d_then_3d_poc2** (6 frames, 3 stereo) - **fork regression guards** for the
  picture order count of an IDR picture, which restarts the count (8.2.1): with
  `pic_order_cnt_type` 0, prevPicOrderCntMsb and prevPicOrderCntLsb are 0 (8.2.1.1),
  with types 1 and 2 FrameNumOffset is 0 (8.2.1.2, 8.2.1.3). Each is `mvc_2d_then_3d`
  with a first sequence of 20 pictures ending at POC 38, more than half of
  MaxPicOrderCntLsb (64) away from 0, or with `pic_order_cnt_type` 1 (an expected
  count growing by 2, 4 and 8 in a cycle of three reference pictures) or 2. The
  decoder carried the count of the base view on from the first sequence, so its IDR
  picture got POC 64, 6 or 32 where the dependent view, which starts there, got 0:
  the views did not pair and the dependent views were never output, and the poc of
  the IDR picture reported to the caller was not 0, which `tests/api_check.c` checks
  on these three. `ground_truth.py` derives both hashes. Produced by
  `tests/gen_mvc_view_frame_num.py` with the fixture name as argument.

## Regenerating

After an intentional, reviewed change to decoded output:

    make                                                  # builds conformance_check + gen_avc deps
    python3 tests/gen_avc.py tests/conformance/mvc-synthetic/<name>.yaml \
            tests/conformance/mvc-synthetic/<name>.264
    ./conformance_check emit tests/conformance/mvc-synthetic <name>

Keep the printed line only if its comment reads `pair_err=0 order_err=0`, then
copy it (without the trailing `# ...`) into `../manifest.txt`.

`mvc_dependent_frame_num_gap.yaml` is itself produced by a generator (the others
are hand-written); regenerate it before the `gen_avc.py` step with:

    python3 tests/gen_gap_stream.py 12 10 0 \
            tests/conformance/mvc-synthetic/mvc_dependent_frame_num_gap.yaml

It is a *paced* fixture, so append a trailing ` 1` to its manifest line by hand
(`emit` prints only the five base fields) and keep its `(frames, frames)` entry
in `ground_truth.py` in sync.
