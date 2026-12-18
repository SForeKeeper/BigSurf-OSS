#include <cassert>
#include <cstdint>
#include <cstring>
#include "../plugin/nvmtl_lk1.h"

static struct stat file() {
    struct stat st; memset(&st, 0, sizeof st);
    st.st_dev = 0x1000004; st.st_ino = 123456; st.st_size = 1250880;
    st.st_mtimespec.tv_sec = 1760000000; st.st_mtimespec.tv_nsec = 5;
    st.st_ctimespec.tv_sec = 1760000001; st.st_ctimespec.tv_nsec = 7;
    return st;
}
static const uint8_t edge[32] = {1, 2, 3}, key[32] = {9};

int main() {
    const struct stat st = file();
    nvmtl_lk1_rec r; nvmtl_lk1_record(&r, &st, edge, key);
    {   // The record of the same file matches; one taken on another device does too (dev is reported, not compared).
        assert(nvmtl_lk1_matches(&r, sizeof r, &st, edge, 0));
        assert(nvmtl_lk1_diff(&r, sizeof r, &st, edge) == 0);
        struct stat other = st; other.st_dev = 0x1000009;
        assert(nvmtl_lk1_matches(&r, sizeof r, &other, edge, 0));
        assert(nvmtl_lk1_diff(&r, sizeof r, &other, edge) == NVMTL_LK1_DEV);
    }
    {   // Another inode, size, mtime, ctime or edge hash does not; the diff names the field.
        struct stat s = st; s.st_ino++; assert(!nvmtl_lk1_matches(&r, sizeof r, &s, edge, 0)); assert(nvmtl_lk1_diff(&r, sizeof r, &s, edge) == NVMTL_LK1_INO);
        s = st; s.st_size++; assert(!nvmtl_lk1_matches(&r, sizeof r, &s, edge, 0)); assert(nvmtl_lk1_diff(&r, sizeof r, &s, edge) == NVMTL_LK1_SIZE);
        s = st; s.st_mtimespec.tv_sec++; assert(!nvmtl_lk1_matches(&r, sizeof r, &s, edge, 0)); assert(nvmtl_lk1_diff(&r, sizeof r, &s, edge) == NVMTL_LK1_MTIME);
        s = st; s.st_mtimespec.tv_nsec++; assert(!nvmtl_lk1_matches(&r, sizeof r, &s, edge, 0));
        s = st; s.st_ctimespec.tv_nsec++; assert(!nvmtl_lk1_matches(&r, sizeof r, &s, edge, 0)); assert(nvmtl_lk1_diff(&r, sizeof r, &s, edge) == NVMTL_LK1_CTIME);
        uint8_t e2[32] = {1, 2, 4};
        assert(!nvmtl_lk1_matches(&r, sizeof r, &st, e2, 0)); assert(nvmtl_lk1_diff(&r, sizeof r, &st, e2) == NVMTL_LK1_EDGE);
        // The test options leave fields out on request.
        s = st; s.st_ctimespec.tv_sec++; assert(nvmtl_lk1_matches(&r, sizeof r, &s, edge, NVMTL_LK1_CTIME));
    }
    {   // A record of the wrong size or magic does not match, whatever is ignored.
        assert(!nvmtl_lk1_matches(&r, sizeof r - 1, &st, edge, 0));
        assert(!nvmtl_lk1_matches(&r, sizeof r - 1, &st, edge, ~0u));
        nvmtl_lk1_rec bad = r; bad.magic[4] = '2';
        assert(nvmtl_lk1_diff(&bad, sizeof bad, &st, edge) == NVMTL_LK1_BAD);
        assert(!nvmtl_lk1_matches(&bad, sizeof bad, &st, edge, 0));
        assert(!nvmtl_lk1_matches(nullptr, 0, &st, edge, 0));
    }
    {   // #110 in-process memo: the same file answers; any changed stat field, the device included, does not.
        nvmtl_lk1_rec m; nvmtl_lk1_record(&m, &st, edge, key);
        assert(nvmtl_lk1_same_file(&m, &st));
        struct stat s = st; s.st_dev++; assert(!nvmtl_lk1_same_file(&m, &s));
        s = st; s.st_ino++; assert(!nvmtl_lk1_same_file(&m, &s));
        s = st; s.st_size--; assert(!nvmtl_lk1_same_file(&m, &s));
        s = st; s.st_mtimespec.tv_nsec++; assert(!nvmtl_lk1_same_file(&m, &s));
        s = st; s.st_ctimespec.tv_sec++; assert(!nvmtl_lk1_same_file(&m, &s));
        s = st; s.st_ctimespec.tv_nsec++; assert(!nvmtl_lk1_same_file(&m, &s));
        nvmtl_lk1_rec bad = m; bad.magic[0] = 'X'; assert(!nvmtl_lk1_same_file(&bad, &st));
    }
    return 0;
}
