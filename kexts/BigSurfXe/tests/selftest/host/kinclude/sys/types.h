/* SPDX-License-Identifier: MIT */
/* host fake over an SDK header of the same name: the SDK one first, then (kenv units only, BSXE_KENV) hostkpi.h */
#include_next <sys/types.h>
#ifdef BSXE_KENV
#include "../hostkpi.h"
#endif
