#!/usr/bin/env python3
# Generate tests/liveness/level_1b.264: a Main profile stream of 176x144 pictures
# signaling level 1b as Main profile does, level_idc 11 with constraint_set3_flag
# (A.3.2), without VUI: an IDR picture and eleven P pictures in display order.
# Level 1b holds 4 frames of this size in its DPB, level 1.1 (level_idc 11 alone)
# 9, so the output trails the decoding by 4 pictures, and the end of the stream
# outputs the last 4 at once, or 9 when taken for level 1.1. Usage:
#   python3 tests/gen_level_1b.py tests/liveness/level_1b.264
import os, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import gen_avc
out = sys.argv[1] if len(sys.argv) > 1 else "tests/liveness/level_1b.264"

W, H = 11, 9
sps = dict(nal_ref_idc=3, nal_unit_type=7, profile_idc=77, constraint_set_flags=[0, 0, 0, 1, 0, 0],
	level_idc=1.1, log2_max_frame_num=4, pic_order_cnt_type=2, max_num_ref_frames=1, chroma_format_idc=1,
	gaps_in_frame_num_value_allowed_flag=0, pic_size_in_mbs={"width": W, "height": H},
	frame_mbs_only_flag=1, direct_8x8_inference_flag=1)
pps = dict(nal_ref_idc=3, nal_unit_type=8, pic_parameter_set_id=0, entropy_coding_mode_flag=0,
	bottom_field_pic_order_in_frame_present_flag=0, num_slice_groups=1,
	num_ref_idx_default_active={"l0": 1, "l1": 1}, weighted_pred_flag=0, weighted_bipred_idc=0,
	pic_init_qp=26, chroma_qp_index_offset=0, deblocking_filter_control_present_flag=1,
	constrained_intra_pred_flag=0, redundant_pic_cnt_present_flag=0)

# Intra_16x16 DC prediction without residual: mid-grey throughout
grey = dict(mb_type=3, intra_chroma_pred_mode=0, mb_qp_delta=0, coeffLevels=[{"nC": 0}])
idr = dict(nal_ref_idc=3, nal_unit_type=5, first_mb_in_slice=0, slice_type=7, pic_parameter_set_id=0,
	frame_num={"bits": 4, "absolute": 0}, idr_pic_id=0, pic_order_cnt={"type": 2},
	no_output_of_prior_pics_flag=0, long_term_reference_flag=0, slice_qp_delta=0,
	disable_deblocking_filter_idc=1, macroblocks_cavlc=[grey] * (W * H))

def p(frame_num):
	return dict(nal_ref_idc=2, nal_unit_type=1, first_mb_in_slice=0, slice_type=5, pic_parameter_set_id=0,
		frame_num={"bits": 4, "absolute": frame_num}, pic_order_cnt={"type": 2},
		num_ref_idx_active={"override_flag": 0, "l0": 1}, slice_qp_delta=0,
		disable_deblocking_filter_idc=1, macroblocks_cavlc=[{"mb_skip_run": W * H}])

nals = [sps, pps, idr] + [p(n) for n in range(1, 12)]

with open(out, "wb") as f: # the NAL loop of gen_avc.main
	for nal in gen_avc.map_dicts(nals):
		f.write(b"\x00\x00\x00\x01")
		bits = 1 << 1
		bits = bits << 2 | nal.nal_ref_idc
		bits = bits << 5 | nal.nal_unit_type
		bits = gen_avc.gen_bits[nal.nal_unit_type](bits, f, nal)
		bits = bits << 1 | 1
		num = bits.bit_length() - 1
		bits ^= 1 << num
		bits <<= -num % 8
		f.write(gen_avc.escape(bits.to_bytes((num + 7) // 8, byteorder="big")))
print(f"wrote {out}")
