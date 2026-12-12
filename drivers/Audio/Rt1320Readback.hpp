// SPDX-License-Identifier: BSD-3-Clause
// Linux-derived readback exclusions follow GPL-2.0-only. See RT1320-NOTICE.md in drivers/Audio.
// Copyright(c) 2024 Realtek Semiconductor Corp.
// The addresses the amplifier's readback comparison leaves out: the ones
// Linux's regmap would not let a driver compare. Line references are to Linux v7.3
// sound/soc/codecs/rt1320-sdw.c: rt1320_volatile_register (:947-1027) lists the
// registers the part changes itself, rt1320_readable_register (:836-945) the ones
// a read is defined for. Every other address an init table writes is compared
// exactly, last write per address, and a difference there is listed
// (ReadbackMismatches, ReadbackMismatchList); an address Linux lists in neither
// way (0xc604, for one) is not excluded because the part read back another
// value. The comparison is a recorded reading and gates nothing: Linux writes
// the preset with regmap_write (:2368) and reads none of it back, and its
// register cache (REGCACHE_MAPLE, :1052) holds the written value for every
// register that is not volatile.
#pragma once
#include <stdint.h>
#include <stddef.h>

namespace BigSurfAudio {
namespace Rt1320 {

enum class Excluded : uint8_t { No, Volatile, NotReadable };

struct ExcludedRange {
    uint32_t first, last;
    Excluded why;
};

// Inside the init-table windows (kInitWindows, Rt1320.hpp): every case of
// rt1320_volatile_register, one entry a case, then every gap
// rt1320_readable_register leaves in those windows (the two DSP memory windows
// have none, :906-907).
constexpr ExcludedRange kReadbackExcluded[] = {
    {0x0000c000, 0x0000c000, Excluded::Volatile},      // :951
    {0x0000c003, 0x0000c003, Excluded::Volatile},      // :952
    {0x0000c081, 0x0000c081, Excluded::Volatile},      // :953
    {0x0000c402, 0x0000c406, Excluded::Volatile},      // :954
    {0x0000c48c, 0x0000c48f, Excluded::Volatile},      // :955
    {0x0000c560, 0x0000c560, Excluded::Volatile},      // :956
    {0x0000c5b5, 0x0000c5b7, Excluded::Volatile},      // :957
    {0x0000c5c3, 0x0000c5c3, Excluded::Volatile},      // :958
    {0x0000c5c8, 0x0000c5c8, Excluded::Volatile},      // :959
    {0x0000c5fc, 0x0000c5ff, Excluded::Volatile},      // :960
    {0x0000c680, 0x0000c683, Excluded::Volatile},      // :961
    {0x0000c820, 0x0000c820, Excluded::Volatile},      // :962
    {0x0000c900, 0x0000c900, Excluded::Volatile},      // :963
    {0x0000c920, 0x0000c920, Excluded::Volatile},      // :964
    {0x0000ca42, 0x0000ca42, Excluded::Volatile},      // :965
    {0x0000ca62, 0x0000ca62, Excluded::Volatile},      // :966
    {0x0000ca82, 0x0000ca82, Excluded::Volatile},      // :967
    {0x0000cd00, 0x0000cd00, Excluded::Volatile},      // :968
    {0x0000ce03, 0x0000ce03, Excluded::Volatile},      // :969
    {0x0000ce10, 0x0000ce10, Excluded::Volatile},      // :970
    {0x0000ce14, 0x0000ce17, Excluded::Volatile},      // :971
    {0x0000ce44, 0x0000ce49, Excluded::Volatile},      // :972
    {0x0000ce4c, 0x0000ce4d, Excluded::Volatile},      // :973
    {0x0000cf0c, 0x0000cf0c, Excluded::Volatile},      // :974
    {0x0000cf10, 0x0000cf25, Excluded::Volatile},      // :975
    {0x0000d486, 0x0000d487, Excluded::Volatile},      // :976
    {0x0000d4e5, 0x0000d4e6, Excluded::Volatile},      // :977
    {0x0000d4e8, 0x0000d4ff, Excluded::Volatile},      // :978
    {0x0000d530, 0x0000d530, Excluded::Volatile},      // :979
    {0x0000d540, 0x0000d541, Excluded::Volatile},      // :980
    {0x0000d543, 0x0000d543, Excluded::Volatile},      // :981
    {0x0000db58, 0x0000db5f, Excluded::Volatile},      // :982
    {0x0000db60, 0x0000db63, Excluded::Volatile},      // :983
    {0x0000db68, 0x0000db69, Excluded::Volatile},      // :984
    {0x0000db6d, 0x0000db6d, Excluded::Volatile},      // :985
    {0x0000db70, 0x0000db71, Excluded::Volatile},      // :986
    {0x0000db76, 0x0000db76, Excluded::Volatile},      // :987
    {0x0000db7a, 0x0000db7a, Excluded::Volatile},      // :988
    {0x0000db7c, 0x0000db7f, Excluded::Volatile},      // :989
    {0x0000dd0c, 0x0000dd13, Excluded::Volatile},      // :990
    {0x0000de02, 0x0000de02, Excluded::Volatile},      // :991
    {0x0000df14, 0x0000df1b, Excluded::Volatile},      // :992
    {0x0000e80b, 0x0000e80b, Excluded::Volatile},      // :993
    {0x0000e83c, 0x0000e847, Excluded::Volatile},      // :994
    {0x0000f01e, 0x0000f01e, Excluded::Volatile},      // :995
    {0x0000f717, 0x0000f719, Excluded::Volatile},      // :996
    {0x0000f720, 0x0000f723, Excluded::Volatile},      // :997
    {0x10007000, 0x10007fff, Excluded::Volatile},      // :998
    {0x1000c000, 0x1000dfff, Excluded::Volatile},      // :999
    {0x1000f008, 0x1000f008, Excluded::Volatile},      // :1000
    {0x1000f021, 0x1000f021, Excluded::Volatile},      // :1001
    {0x3fc2ab80, 0x3fc2ac4c, Excluded::Volatile},      // :1011
    {0x3fc2b780, 0x3fc2b780, Excluded::Volatile},      // :1012
    {0x3fc2bf80, 0x3fc2bf83, Excluded::Volatile},      // :1013
    {0x3fc2bfc0, 0x3fc2bfc8, Excluded::Volatile},      // :1014
    {0x3fc2d300, 0x3fc2d3cc, Excluded::Volatile},      // :1015
    {0x3fc2dfc0, 0x3fc2dfc8, Excluded::Volatile},      // :1016
    {0x3fe2e000, 0x3fe2e003, Excluded::Volatile},      // :1017
    {0x0000c087, 0x0000c3ff, Excluded::NotReadable},   // between :840 and :841
    {0x0000c40a, 0x0000c47f, Excluded::NotReadable},   // between :841 and :842
    {0x0000c490, 0x0000c4bf, Excluded::NotReadable},   // between :842 and :843
    {0x0000c4c5, 0x0000c4df, Excluded::NotReadable},   // between :843 and :844
    {0x0000c4e8, 0x0000c4ff, Excluded::NotReadable},   // between :844 and :845
    {0x0000c501, 0x0000c55f, Excluded::NotReadable},   // between :845 and :846
    {0x0000c56c, 0x0000c56f, Excluded::NotReadable},   // between :846 and :847
    {0x0000c571, 0x0000c57f, Excluded::NotReadable},   // between :847 and :848
    {0x0000c59b, 0x0000c5af, Excluded::NotReadable},   // between :848 and :849
    {0x0000c610, 0x0000c63f, Excluded::NotReadable},   // between :849 and :850
    {0x0000c650, 0x0000c66f, Excluded::NotReadable},   // between :850 and :851
    {0x0000c671, 0x0000c67f, Excluded::NotReadable},   // between :851 and :852
    {0x0000c684, 0x0000c6ff, Excluded::NotReadable},   // between :852 and :853
    {0x0000c770, 0x0000c7ff, Excluded::NotReadable},   // between :853 and :854
    {0x0000c802, 0x0000c81f, Excluded::NotReadable},   // between :854 and :855
    {0x0000c821, 0x0000c8ff, Excluded::NotReadable},   // between :855 and :856
    {0x0000c902, 0x0000c91f, Excluded::NotReadable},   // between :856 and :857
    {0x0000c922, 0x0000c9ff, Excluded::NotReadable},   // between :857 and :858
    {0x0000ca08, 0x0000ca1f, Excluded::NotReadable},   // between :858 and :859
    {0x0000ca28, 0x0000ca3f, Excluded::NotReadable},   // between :859 and :860
    {0x0000ca4c, 0x0000ca5f, Excluded::NotReadable},   // between :860 and :861
    {0x0000ca69, 0x0000ca7f, Excluded::NotReadable},   // between :861 and :862
    {0x0000ca89, 0x0000caff, Excluded::NotReadable},   // between :862 and :863
    {0x0000cb0d, 0x0000cbff, Excluded::NotReadable},   // between :863 and :864
    {0x0000cc13, 0x0000cc7f, Excluded::NotReadable},   // between :864 and :865
    {0x0000cc82, 0x0000ccff, Excluded::NotReadable},   // between :865 and :866
    {0x0000cd01, 0x0000cd7f, Excluded::NotReadable},   // between :866 and :867
    {0x0000cd83, 0x0000cdff, Excluded::NotReadable},   // between :867 and :868
    {0x0000ce4e, 0x0000ceff, Excluded::NotReadable},   // between :868 and :869
    {0x0000cf26, 0x0000cfff, Excluded::NotReadable},   // between :869 and :870
    {0x0000d404, 0x0000d40f, Excluded::NotReadable},   // between :874 and :875
    {0x0000d418, 0x0000d46f, Excluded::NotReadable},   // between :875 and :876
    {0x0000d498, 0x0000d4db, Excluded::NotReadable},   // between :876 and :877
    {0x0000d510, 0x0000d51f, Excluded::NotReadable},   // between :877 and :878
    {0x0000d544, 0x0000d55f, Excluded::NotReadable},   // between :878 and :879
    {0x0000d5f0, 0x0000d5ff, Excluded::NotReadable},   // between :879 and :880
    {0x0000d664, 0x0000d9ff, Excluded::NotReadable},   // between :880 and :881
    {0x0000da6f, 0x0000da7f, Excluded::NotReadable},   // between :881 and :882
    {0x0000da9f, 0x0000daff, Excluded::NotReadable},   // between :882 and :883
    {0x0000db80, 0x0000dbff, Excluded::NotReadable},   // between :883 and :884
    {0x0000dc01, 0x0000dc1f, Excluded::NotReadable},   // between :884 and :885
    {0x0000dc22, 0x0000dcff, Excluded::NotReadable},   // between :885 and :886
    {0x0000dd18, 0x0000ddff, Excluded::NotReadable},   // between :886 and :887
    {0x0000de0a, 0x0000deff, Excluded::NotReadable},   // between :887 and :888
    {0x0000df1c, 0x0000dfff, Excluded::NotReadable},   // between :888 and :889
    {0x0000e848, 0x0000f01d, Excluded::NotReadable},   // between :889 and :890
    {0x0000f01f, 0x0000f716, Excluded::NotReadable},   // between :890 and :891
    {0x0000f71a, 0x0000f71f, Excluded::NotReadable},   // between :891 and :892
    {0x0000f724, 0x0000ffff, Excluded::NotReadable},   // after :892
    {0x10007000, 0x10007fff, Excluded::NotReadable},   // no case in :836-945
    {0x1000c000, 0x1000cd90, Excluded::NotReadable},   // before :893
    {0x1000cd97, 0x1000cffd, Excluded::NotReadable},   // between :893 and :894
    {0x1000d000, 0x1000f007, Excluded::NotReadable},   // between :894 and :895
    {0x1000f009, 0x1000f020, Excluded::NotReadable},   // between :895 and :896
    {0x1000f022, 0x1000ffff, Excluded::NotReadable},   // after :896
};
constexpr size_t kReadbackExcludedCount = sizeof(kReadbackExcluded) / sizeof(kReadbackExcluded[0]);

constexpr Excluded readbackExcluded(uint32_t address) {
    for (size_t i = 0; i < kReadbackExcludedCount; ++i)
        if (address >= kReadbackExcluded[i].first && address <= kReadbackExcluded[i].last) return kReadbackExcluded[i].why;
    return Excluded::No;
}

}  // namespace Rt1320
}  // namespace BigSurfAudio
