// SPDX-License-Identifier: AGPL-3.0-or-later
/* zb_demod_variant.h - compile-time choice of the demodulator (private to zb_phy). */
#ifndef ZB_DEMOD_VARIANT_H
#define ZB_DEMOD_VARIANT_H

#include "zb_demod.h"

#define ZB_DEMOD_VARIANT_REFERENCE 0 /**< zb_demod_ref.c: port of the MIT reference, for comparison. */
#define ZB_DEMOD_VARIANT_COHERENT 1  /**< zb_demod.c: symbol-coherent receiver, the default. */

#ifndef ZB_DEMOD_VARIANT
#define ZB_DEMOD_VARIANT ZB_DEMOD_VARIANT_COHERENT
#endif

#endif /* ZB_DEMOD_VARIANT_H */
