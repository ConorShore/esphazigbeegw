// SPDX-License-Identifier: AGPL-3.0-or-later
/* The reference receiver under other names, so that both variants fit into one program. */
#define zb_demod_init ref_demod_init
#define zb_demod_reset ref_demod_reset
#define zb_demod_feed ref_demod_feed
#define zb_demod_in_frame ref_demod_in_frame
#define zb_demod_frame_end ref_demod_frame_end
#define ZB_DEMOD_VARIANT 0
#include "../../../../firmware/components/zb_phy/src/zb_demod_ref.c"
