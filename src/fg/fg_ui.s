/* Two passes for data-only mode that find out what is UI in a frame (FW14-DATA-ONLY-RESEARCH.md,
 * section 6.10). Both run inside GTA's own command buffer:
 *   fg_ui_clean  after the finished scene is in the display buffer, before the UI goes on it:
 *                keeps the brightness of every 2x2 pixels, one byte each
 *   fg_ui_mask   just before the flip: compares, and writes a mask
 * The mask has 8 bytes for every 16x8 pixels, line by line: one bit for each 2x2, first the UI
 * itself, then grown by one all around, so that nothing read next to it touches the UI.
 *
 *   s[0:1]: +0x00 T# of the display buffer (3840x2160)
 *           +0x20 u64 base of all that follows
 *           +0x28 u32 brightness, up to the byte at +0x30;  +0x2c u32 the same for the rest
 *           +0x34 u32 mask
 * Dispatch: wave64, 8x8 threads: 60x135 groups for the first, 30x34 for the second. */
.text
.macro brightness out, x, y         /* v[17:28] and s[20:22] as well; the four pixels at 2x, 2y */
    v_lshlrev_b32 v5, 1, \x
    v_lshlrev_b32 v6, 1, \y
    v_add_nc_u32 v11, 1, v5
    v_mov_b32 v12, v6
    v_mov_b32 v13, v5
    v_add_nc_u32 v14, 1, v6
    v_mov_b32 v15, v11
    v_mov_b32 v16, v14
    image_load v[17:19], v[5:6],   s[4:11] dmask:0x7 dim:SQ_RSRC_IMG_2D
    image_load v[20:22], v[11:12], s[4:11] dmask:0x7 dim:SQ_RSRC_IMG_2D
    image_load v[23:25], v[13:14], s[4:11] dmask:0x7 dim:SQ_RSRC_IMG_2D
    image_load v[26:28], v[15:16], s[4:11] dmask:0x7 dim:SQ_RSRC_IMG_2D
    s_waitcnt vmcnt(0)
    v_add_f32 v17, v17, v20
    v_add_f32 v18, v18, v21
    v_add_f32 v19, v19, v22
    v_add_f32 v17, v17, v23
    v_add_f32 v18, v18, v24
    v_add_f32 v19, v19, v25
    v_add_f32 v17, v17, v26
    v_add_f32 v18, v18, v27
    v_add_f32 v19, v19, v28
    v_mul_f32 v17, s20, v17
    v_mul_f32 v18, s21, v18
    v_mul_f32 v19, s22, v19
    v_add_f32 \out, v17, v18
    v_add_f32 \out, \out, v19
.endm
.macro setup
    s_load_dwordx8 s[4:11],  s[0:1], 0x00 glc dlc
    s_load_dwordx8 s[12:19], s[0:1], 0x20 glc dlc
    s_lshl_b32 s2, s2, 3
    s_lshl_b32 s3, s3, 3
    v_add_nc_u32 v2, s2, v0
    v_add_nc_u32 v3, s3, v1
    s_mov_b32 s20, 0x41987d71           /* 255 / 4 * 0.299 */
    s_mov_b32 s21, 0x4215af5c           /* 255 / 4 * 0.587 */
    s_mov_b32 s22, 0x40e88f5c           /* 255 / 4 * 0.114 */
    s_mov_b32 s23, 0x780                /* 1920 */
    s_waitcnt lgkmcnt(0)
.endm

.globl fg_ui_clean
.p2align 8
fg_ui_clean:
    setup
    v_lshlrev_b32 v7, 2, v2             /* a thread does four in a row */
    v_mad_u32_u24 v4, v3, s23, v7
    v_cmp_gt_u32 vcc, s16, v4
    v_add_nc_u32 v8, s14, v4
    v_add_nc_u32 v9, s15, v4
    v_cndmask_b32 v4, v9, v8, vcc
    v_mov_b32 v10, 0
.irp shift, 0, 8, 16, 24
    brightness v8, v7, v3
    v_add_f32 v8, 0.5, v8
    v_cvt_u32_f32 v8, v8
    v_lshlrev_b32 v8, \shift, v8
    v_or_b32 v10, v10, v8
    v_add_nc_u32 v7, 1, v7
.endr
    global_store_dword v4, v10, s[12:13]
    s_waitcnt_vscnt null, 0
    s_endpgm

.org 0x400                              /* FG_UI_MASK_PGM */
.globl fg_ui_mask
fg_ui_mask:
    setup
    v_mov_b32 v29, 0                    /* the mask as it is */
    v_mov_b32 v30, 0                    /* and grown */
    v_mov_b32 v32, 0                    /* the line before, and the one before that */
    v_mov_b32 v33, 0
    s_mov_b32 s24, 0                    /* six lines: the four and one more on both sides */
.Lline:
    v_lshlrev_b32 v3, 2, v3
    v_add_nc_u32 v3, s24, v3
    v_sub_nc_u32 v3, v3, 1              /* above the picture this is a huge number */
    v_mov_b32 v31, 0
    s_mov_b32 s25, 0                    /* ten columns: the eight and one more on both sides */
.Lcolumn:
    v_lshlrev_b32 v7, 3, v2
    v_add_nc_u32 v7, s25, v7
    v_sub_nc_u32 v7, v7, 1
    v_cmp_gt_u32_e64 s[26:27], s23, v7
    v_cmp_gt_u32_e64 s[28:29], 0x438, v3 /* 1080 */
    s_and_b64 s[26:27], s[26:27], s[28:29]
    brightness v8, v7, v3
    v_mad_u32_u24 v4, v3, s23, v7
    v_cndmask_b32_e64 v4, 0, v4, s[26:27]
    v_cmp_gt_u32 vcc, s16, v4
    v_add_nc_u32 v9, s14, v4
    v_add_nc_u32 v10, s15, v4
    v_cndmask_b32 v4, v10, v9, vcc
    global_load_ubyte v4, v4, s[12:13]
    s_waitcnt vmcnt(0)
    v_cvt_f32_u32 v4, v4
    v_sub_f32 v4, v4, v8
    v_cmp_lt_f32_e64 s[28:29], 0x40200000, |v4| /* 2.5: more than rounding can do */
    s_and_b64 s[26:27], s[26:27], s[28:29]
    s_lshl_b32 s30, 1, s25
    v_mov_b32 v4, s30
    v_cndmask_b32_e64 v4, 0, v4, s[26:27]
    v_or_b32 v31, v31, v4
    s_add_u32 s25, s25, 1
    s_cmp_lg_u32 s25, 10
    s_cbranch_scc1 .Lcolumn

    v_lshlrev_b32 v4, 1, v31            /* grow to the left and right */
    v_lshrrev_b32 v5, 1, v31
    v_or3_b32 v4, v4, v5, v31
    v_bfe_u32 v4, v4, 1, 8
    /* As it is, but without holes: where white letters and a dark box happen to even out, both
     * neighbours on a line across are UI. That takes the line below, so it is one behind. */
    v_lshlrev_b32 v5, 1, v32
    v_lshrrev_b32 v6, 1, v32
    v_and_b32 v5, v5, v6
    v_and_b32 v6, v31, v33
    v_or3_b32 v5, v5, v6, v32
    v_bfe_u32 v5, v5, 1, 8
    v_mov_b32 v33, v32
    v_mov_b32 v32, v31
    /* Line n of the six: grown it is lines n - 2 to n of the mask. */
    s_sub_u32 s25, s24, 2
    s_lshl_b32 s31, s25, 3
    s_cmp_lt_u32 s25, 4
    s_cselect_b32 s30, 0xff, 0
    v_and_b32 v5, s30, v5
    v_lshlrev_b32 v5, s31, v5
    v_or_b32 v29, v29, v5
.irp back, 0, 1, 2
    s_sub_u32 s25, s24, \back
    s_lshl_b32 s31, s25, 3
    s_cmp_lt_u32 s25, 4
    s_cselect_b32 s30, 0xff, 0
    v_and_b32 v5, s30, v4
    v_lshlrev_b32 v5, s31, v5
    v_or_b32 v30, v30, v5
.endr
    v_add_nc_u32 v3, s3, v1
    s_add_u32 s24, s24, 1
    s_cmp_lg_u32 s24, 6
    s_cbranch_scc1 .Lline

    v_mov_b32 v4, 0xf0                  /* 240 in a line */
    v_mad_u32_u24 v4, v3, v4, v2
    v_lshl_add_u32 v4, v4, 3, s17
    v_add_nc_u32 v5, 4, v4
    v_cmp_gt_u32_e64 s[26:27], 0x10e, v3 /* 270 */
    s_mov_b64 exec, s[26:27]
    global_store_dword v4, v29, s[12:13]
    global_store_dword v5, v30, s[12:13]
    s_waitcnt_vscnt null, 0
    s_endpgm
