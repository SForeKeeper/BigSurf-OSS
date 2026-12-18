#include <cassert>
#include <cstdint>
#include "../plugin/nvmtl_dyn_state.h"

static const void *h(uintptr_t i) { return reinterpret_cast<const void *>(i * 16); }

int main() {
    {   // Equal pipeline, topology and vertex binding emit nothing; a change emits.
        nvmtl_dyn_state d{};
        assert(nvmtl_dyn_pipeline(&d, h(1), 0) && !nvmtl_dyn_pipeline(&d, h(1), 0) && nvmtl_dyn_pipeline(&d, h(2), 0));
        assert(nvmtl_dyn_topology(&d, 3) && !nvmtl_dyn_topology(&d, 3) && nvmtl_dyn_topology(&d, 4));
        assert(nvmtl_dyn_topology(&d, 0) && !nvmtl_dyn_topology(&d, 0));   // point list is a value, not "unknown"
        assert(nvmtl_dyn_vertex_buffer(&d, 1, h(7), 0, 0) && !nvmtl_dyn_vertex_buffer(&d, 1, h(7), 0, 0));
        assert(nvmtl_dyn_vertex_buffer(&d, 1, h(7), 64, 0) && nvmtl_dyn_vertex_buffer(&d, 1, h(8), 64, 0));
        assert(nvmtl_dyn_vertex_buffer(&d, 1, h(8), 64, 16) && !nvmtl_dyn_vertex_buffer(&d, 1, h(8), 64, 16));
        assert(nvmtl_dyn_vertex_buffer(&d, 2, h(8), 64, 16));   // per index
    }
    {   // A new pass emits everything again.
        nvmtl_dyn_state d{};
        nvmtl_dyn_pipeline(&d, h(1), 0); nvmtl_dyn_topology(&d, 3); nvmtl_dyn_vertex_buffer(&d, 0, h(7), 0, 0);
        nvmtl_dyn_forget(&d);
        assert(nvmtl_dyn_pipeline(&d, h(1), 0) && nvmtl_dyn_topology(&d, 3) && nvmtl_dyn_vertex_buffer(&d, 0, h(7), 0, 0));
    }
    {   // A pipeline with dynamic strides needs its vertex buffers (and strides) bound again; a static one does not.
        nvmtl_dyn_state d{};
        nvmtl_dyn_pipeline(&d, h(1), 0); nvmtl_dyn_vertex_buffer(&d, 0, h(7), 0, 0);
        nvmtl_dyn_pipeline(&d, h(2), 0);
        assert(!nvmtl_dyn_vertex_buffer(&d, 0, h(7), 0, 0));
        nvmtl_dyn_pipeline(&d, h(3), 1);
        assert(nvmtl_dyn_vertex_buffer(&d, 0, h(7), 0, 32));
        assert(!nvmtl_dyn_pipeline(&d, h(3), 1) && !nvmtl_dyn_vertex_buffer(&d, 0, h(7), 0, 32));
        nvmtl_dyn_pipeline(&d, h(4), 1);
        assert(nvmtl_dyn_vertex_buffer(&d, 0, h(7), 0, 32));
    }
    {   // No pipeline yet is never "the same".
        nvmtl_dyn_state d{};
        assert(nvmtl_dyn_pipeline(&d, nullptr, 0));
    }
    {   // #971: the provoking vertex mode and the index buffer binding. First vertex is a value, not "unknown".
        nvmtl_dyn_state d{};
        assert(nvmtl_dyn_provoking(&d, 0) && !nvmtl_dyn_provoking(&d, 0) && nvmtl_dyn_provoking(&d, 1) && !nvmtl_dyn_provoking(&d, 1));
        assert(nvmtl_dyn_index_buffer(&d, h(5), 0, 0) && !nvmtl_dyn_index_buffer(&d, h(5), 0, 0));
        assert(nvmtl_dyn_index_buffer(&d, h(5), 0, 1) && nvmtl_dyn_index_buffer(&d, h(5), 8, 1) && nvmtl_dyn_index_buffer(&d, h(6), 8, 1));
        assert(!nvmtl_dyn_index_buffer(&d, h(6), 8, 1));
        nvmtl_dyn_forget(&d);   // a new pass sends both again
        assert(nvmtl_dyn_provoking(&d, 1) && nvmtl_dyn_index_buffer(&d, h(6), 8, 1));
    }
    return 0;
}
