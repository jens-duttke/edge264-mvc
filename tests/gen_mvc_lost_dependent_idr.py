#!/usr/bin/env python3
# Generate tests/liveness/mvc_lost_dependent_idr.264: an 11x9-macroblock Stereo
# High stream at level 1, whose DPB holds 4 frames per view, of three GOPs in both
# views. Each picture is flat grey but for its last macroblock, I_PCM with a luma
# per view and POC, and each GOP pairs a reference picture with a reference picture
# shown before it, coded after it. The POC of the first GOP runs past a wrap of
# pic_order_cnt_lsb. The dependent IDR picture of the second GOP is missing, as
# when a transport stream loses it, so the dependent pictures of that GOP keep
# counting their POC from the first GOP and never match a base view. The third GOP
# is complete in both views.
#
# Those dependent pictures never come out, but they were held for output for the
# rest of the stream, filling the DPB, so every later base picture was bumped one
# picture early and the output came out of display order for good. A dependent view
# that matches neither of the base views around it by the time a further base view
# starts is now dropped from the output. The base view must come out in POC order
# in each GOP. Usage:
#   python3 tests/gen_mvc_lost_dependent_idr.py tests/liveness/mvc_lost_dependent_idr.264
import os, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import gen_avc
out = sys.argv[1] if len(sys.argv) > 1 else "tests/liveness/mvc_lost_dependent_idr.264"

W, H = 11, 9 # the largest picture of level 1, which holds 4 frames per view
vui = dict(overscan_appropriate_flag=-1, pic_struct_present_flag=0, motion_vectors_over_pic_boundaries_flag=1,
	log2_max_mv_length_horizontal=16, log2_max_mv_length_vertical=16, max_num_reorder_frames=1,
	max_dec_frame_buffering=4)
seq = dict(nal_ref_idc=3, constraint_set_flags=[0, 0, 0, 0, 0, 0], level_idc=1, chroma_format_idc=1,
	bit_depth={"luma": 8, "chroma": 8}, log2_max_frame_num=10, pic_order_cnt_type=0,
	log2_max_pic_order_cnt_lsb=4, max_num_ref_frames=2, gaps_in_frame_num_value_allowed_flag=1,
	pic_size_in_mbs={"width": W, "height": H}, frame_mbs_only_flag=1, direct_8x8_inference_flag=0,
	vui_parameters=vui)
sps = dict(seq, nal_unit_type=7, profile_idc=66)
ssps = dict(seq, nal_unit_type=15, profile_idc=128, qpprime_y_zero_transform_bypass_flag=0,
	view_ids=[0, 1], num_anchor_refs={"l0": 0, "l1": 0}, num_non_anchor_refs={"l0": 0, "l1": 0},
	level_values_signalled=[{"idc": 1, "operation_points": [{"temporal_id": 0, "target_views": [0, 1], "num_views": 2}]}])
def pps(id):
	return dict(nal_ref_idc=3, nal_unit_type=8, pic_parameter_set_id=id, entropy_coding_mode_flag=0,
		bottom_field_pic_order_in_frame_present_flag=0, num_slice_groups=1,
		num_ref_idx_default_active={"l0": 1, "l1": 1}, weighted_pred_flag=0, weighted_bipred_idc=0,
		pic_init_qp=0, chroma_qp_index_offset=0, deblocking_filter_control_present_flag=0,
		constrained_intra_pred_flag=0, redundant_pic_cnt_present_flag=0)

# A flat grey picture (Intra_16x16 DC prediction without residual in an IDR
# picture, P_Skip otherwise) whose last macroblock is I_PCM with a luma that
# tells the picture apart
def mbs(slice_type, luma):
	pcm = dict(mb_type=25 if slice_type == 2 else 30,
		pcm_samples={"bits_Y": 8, "bits_C": 8, "Y": [luma] * 256, "Cb": [128] * 64, "Cr": [128] * 64})
	if slice_type != 2:
		return [dict(mb_skip_run=W * H - 1)] + [{}] * (W * H - 2) + [pcm]
	dc = dict(mb_type=3, intra_chroma_pred_mode=0, mb_qp_delta=0, coeffLevels=[{"nC": 0, "c": []}])
	return [dc] * (W * H - 1) + [pcm]

def view(view_id, idr, nal_ref_idc, frame_num, poc, gop):
	slice_type = 2 if idr else 0
	ext = dict(non_idr_flag=0 if idr else 1, priority_id=0, view_id=view_id, temporal_id=0,
		anchor_pic_flag=1 if idr else 0, inter_view_flag=0 if view_id else 1)
	s = dict(nal_ref_idc=nal_ref_idc, first_mb_in_slice=0, slice_type=slice_type, pic_parameter_set_id=view_id,
		frame_num={"bits": 10, "absolute": frame_num}, pic_order_cnt={"type": 0, "bits": 4, "absolute": poc},
		slice_qp_delta=0, macroblocks_cavlc=mbs(slice_type, 16 + 96 * view_id + 2 * poc + gop))
	s.update(dict(idr_pic_id=gop, no_output_of_prior_pics_flag=0, long_term_reference_flag=0) if idr else
		dict(num_ref_idx_active={"override_flag": 0, "l0": 1}))
	if view_id:
		return [dict(s, nal_unit_type=20, **ext)]
	return [dict(nal_ref_idc=nal_ref_idc, nal_unit_type=14, **ext), dict(s, nal_unit_type=5 if idr else 1)]

# An IDR picture then pairs of a reference picture 4 POCs on and a non-reference
# picture between, coded out of display order
def gop(pairs):
	frames = [(True, 1, 0, 0)]
	for n in range(pairs):
		frames += [(False, 1, 2 * n + 1, 4 * n + 4), (False, 1, 2 * n + 2, 4 * n + 2)]
	return frames

gops = [gop(6), gop(6), gop(6)]
nals = [sps, pps(0), ssps, pps(1)]
for g, frames in enumerate(gops):
	for idr, nal_ref_idc, frame_num, poc in frames:
		nals += view(0, idr, nal_ref_idc, frame_num, poc, g)
		if not (g == 1 and idr): # the lost dependent IDR picture
			nals += view(1, idr, nal_ref_idc, frame_num, poc, g)

with open(out, "wb") as f: # the NAL loop of gen_avc.main
	for nal in gen_avc.map_dicts(nals):
		f.write(b"\x00\x00\x00\x01")
		bits = 1 << 1
		bits = bits << 2 | nal.nal_ref_idc
		bits = bits << 5 | nal.nal_unit_type
		bits = gen_avc.gen_bits[nal.nal_unit_type](bits, f, nal)
		if nal.nal_unit_type != 14: # a prefix NAL unit has no RBSP
			bits = bits << 1 | 1
		num = bits.bit_length() - 1
		bits ^= 1 << num
		bits <<= -num % 8
		f.write(gen_avc.escape(bits.to_bytes((num + 7) // 8, byteorder="big")))
print(f"wrote {out}")
