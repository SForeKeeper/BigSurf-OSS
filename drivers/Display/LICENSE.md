MIT License

Copyright (c) 2026 BigSurf contributors

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.

Source attribution
------------------

Register definitions, literal C10 PLL/signal tables, and hardware sequences were transcribed
from these permissively licensed Linux display sources at pinned commit
c03c1a14507dfaf8b856c2608f9ac216021fc222:

- drivers/gpu/drm/i915/display/intel_opregion.c
  Copyright 2008 Intel Corporation <hong.liu@intel.com>
  Copyright 2008 Red Hat <mjg@redhat.com>
- drivers/gpu/drm/i915/display/intel_vbt_defs.h
  Copyright (c) 2006-2016 Intel Corporation
- drivers/gpu/drm/i915/display/intel_dp.c
  Copyright (c) 2008 Intel Corporation
- drivers/gpu/drm/i915/display/intel_bios.c
  Copyright (c) 2006 Intel Corporation
- drivers/gpu/drm/i915/display/intel_dp_aux.c
  Copyright (c) 2020-2021 Intel Corporation
- drivers/gpu/drm/i915/display/intel_dp_aux_regs.h
  Copyright (c) 2022 Intel Corporation
- drivers/gpu/drm/i915/display/intel_backlight_regs.h
  Copyright (c) 2022 Intel Corporation
- drivers/gpu/drm/i915/display/intel_backlight.c
  Copyright (c) 2021 Intel Corporation
- drivers/gpu/drm/i915/display/intel_pps_regs.h
  Copyright (c) 2023 Intel Corporation
- drivers/gpu/drm/i915/display/intel_pps.c
  Copyright (c) 2020 Intel Corporation
- drivers/gpu/drm/i915/display/intel_dp_link_training.c
  Copyright (c) 2008-2015 Intel Corporation
- drivers/gpu/drm/display/drm_dp_helper.c
  Copyright (c) 2009 Keith Packard
- include/drm/display/drm_dp.h
  Copyright (c) 2008 Keith Packard
- drivers/gpu/drm/i915/display/intel_cx0_phy.c and intel_cx0_phy_regs.h
  Copyright (c) 2023 Intel Corporation
- drivers/gpu/drm/i915/display/intel_ddi.c
  Copyright (c) 2012 Intel Corporation
- drivers/gpu/drm/i915/display/intel_ddi_buf_trans.c
  Copyright (c) 2020 Intel Corporation
- drivers/gpu/drm/i915/display/intel_pmdemand.c
  Copyright (c) 2023 Intel Corporation
- drivers/gpu/drm/i915/display/intel_display.c
  Copyright (c) 2006-2007 Intel Corporation
- drivers/gpu/drm/i915/display/skl_universal_plane.c
  Copyright (c) 2020 Intel Corporation
- drivers/gpu/drm/i915/display/skl_universal_plane_regs.h
  Copyright (c) 2024 Intel Corporation
- drivers/gpu/drm/i915/display/intel_display_regs.h
  Copyright (c) 2025 Intel Corporation
- drivers/gpu/drm/i915/display/intel_display_power_map.c and intel_display_power_well.c
  Copyright (c) 2022 Intel Corporation
- drivers/gpu/drm/i915/display/skl_watermark.c
  Copyright (c) 2022 Intel Corporation
- drivers/gpu/drm/i915/display/skl_watermark_regs.h
  Copyright (c) 2023 Intel Corporation
- drivers/gpu/drm/i915/display/intel_fixed.h (rounding semantics)
  Copyright (c) 2018 Intel Corporation
- drivers/gpu/drm/i915/display/intel_cdclk.c
  Copyright (c) 2006-2017 Intel Corporation
- drivers/gpu/drm/i915/display/intel_crtc.c
  Copyright (c) 2020 Intel Corporation
- drivers/gpu/drm/i915/display/intel_dbuf_bw.c
  Copyright (c) 2025 Intel Corporation
- drivers/gpu/drm/i915/display/intel_psr_regs.h, intel_vdsc_regs.h and intel_dsb_regs.h
  Copyright (c) 2023 Intel Corporation
- drivers/gpu/drm/i915/display/intel_fbc_regs.h and intel_vrr_regs.h
  Copyright (c) 2024 Intel Corporation
- drivers/gpu/drm/i915/display/intel_cursor_regs.h
  Copyright (c) 2024 Intel Corporation
- drivers/gpu/drm/i915/display/skl_prefill.c and skl_prefill.h
  Copyright (c) 2025 Intel Corporation
- drivers/gpu/drm/i915/display/intel_bw.c
  Copyright (c) 2019 Intel Corporation
- drivers/gpu/drm/i915/display/intel_dram.c
  Copyright (c) 2020 Intel Corporation
- drivers/gpu/drm/i915/display/intel_flipq.c
  Copyright (c) 2025 Intel Corporation
- drivers/gpu/drm/i915/display/intel_dmc_regs.h
  Copyright (c) 2022 Intel Corporation
- drivers/gpu/drm/i915/display/intel_dmc.c
  Copyright (c) 2014 Intel Corporation
- drivers/gpu/drm/i915/display/intel_dsb.c
  Copyright (c) 2019 Intel Corporation

The MIT permission and warranty notice above applies to the Intel material,
including the literal data retained in LunarNative.cpp. No reference-tree
program is invoked to select or generate those tables.


OpRegion permission notice (intel_opregion.c)
------------------------------------------

Copyright 2008 Intel Corporation <hong.liu@intel.com>
Copyright 2008 Red Hat <mjg@redhat.com>

Permission is hereby granted, free of charge, to any person obtaining
a copy of this software and associated documentation files (the
"Software"), to deal in the Software without restriction, including
without limitation the rights to use, copy, modify, merge, publish,
distribute, sub license, and/or sell copies of the Software, and to
permit persons to whom the Software is furnished to do so, subject to
the following conditions:

The above copyright notice and this permission notice (including the
next paragraph) shall be included in all copies or substantial
portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
NON-INFRINGEMENT. IN NO EVENT SHALL INTEL AND/OR ITS SUPPLIERS BE
LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN
ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.

Keith Packard permission notice (drm_dp_helper.c / drm_dp.h)
--------------------------------------------------------

Permission to use, copy, modify, distribute, and sell this software and its
documentation for any purpose is hereby granted without fee, provided that
the above copyright notice appear in all copies and that both that copyright
notice and this permission notice appear in supporting documentation, and
that the name of the copyright holders not be used in advertising or
publicity pertaining to distribution of the software without specific,
written prior permission. The copyright holders make no representations
about the suitability of this software for any purpose. It is provided "as
is" without express or implied warranty.

THE COPYRIGHT HOLDERS DISCLAIM ALL WARRANTIES WITH REGARD TO THIS SOFTWARE,
INCLUDING ALL IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS, IN NO
EVENT SHALL THE COPYRIGHT HOLDERS BE LIABLE FOR ANY SPECIAL, INDIRECT OR
CONSEQUENTIAL DAMAGES OR ANY DAMAGES WHATSOEVER RESULTING FROM LOSS OF USE,
DATA OR PROFITS, WHETHER IN AN ACTION OF CONTRACT, NEGLIGENCE OR OTHER
TORTIOUS ACTION, ARISING OUT OF OR IN CONNECTION WITH THE USE OR PERFORMANCE
OF THIS SOFTWARE.
