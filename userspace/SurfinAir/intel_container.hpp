// Container ingress for the Intel harness (#105 N6.1). BIGSURF_INGRESS=container: after the harness's evaluation
// lowerings (profiles, framebuffer emulation, kernel storage images), each stage goes through the plugin contract
// adapter (frontend/plugin_adapter.cpp), is written to a container and reaches the ICD through the private pNext
// structure of bsn.h; the patched vk_pipeline.c deserializes it with ANV's compiler options. Resources are bound the
// way the Metal plugin binds them, from the sidecar: set 0 vertex/kernel, set 1 fragment, the address table at 640
// (a dynamic uniform buffer of buffer addresses), textures 32+n, samplers 160+n, storage textures 480+n.
#pragma once
#include "frontend/plugin_adapter.h"

static bool containerIngress() {
  const char *e = std::getenv("BIGSURF_INGRESS");
  if (!e || !*e) return false;
  if (std::string(e) != "container") throw AirError("BIGSURF_INGRESS must be container or unset");
  return true;
}

struct StageContainer {
  std::vector<uint8_t> bytes;
  const bsn_sidecar *side = nullptr;
  bsn_pipeline_shader_stage_container_info info{};
  void adapt(AirFrontendResult &shader, uint32_t flags) {
    BsnAdaptOptions o; o.flags = flags; o.keep_bound_resources = true;
    if (shader.stage == MESA_SHADER_COMPUTE) for (int i = 0; i < 3; i++) o.local_size[i] = shader.nir->info.workgroup_size[i];
    std::vector<uint8_t> sidecar = bsn_adapt(shader, o);
    set(bsn_container_write(shader.nir, bsn_stage_of(shader.stage), sidecar));
  }
  void set(std::vector<uint8_t> b) {
    bytes = std::move(b);
    if (bsn_container_view(bytes.data(), bytes.size(), bsn_build_id(), nullptr, nullptr, nullptr, &side) != BSN_OK)
      throw AirError("container does not read back");
    info.sType = BSN_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CONTAINER; info.data = bytes.data(); info.size = bytes.size();
  }
  // bsn_link of a fragment container to its vertex container; the harness has linked the NIR already, so a move here
  // means the two link rules disagree.
  void link(const StageContainer &vs) {
    void *out = nullptr; size_t n = 0; char err[256];
    int rc = bsn_link(vs.bytes.data(), vs.bytes.size(), bytes.data(), bytes.size(), &out, &n, err, sizeof err);
    if (rc) throw AirError(std::string("bsn_link: ") + err);
    if (out) { bsn_free(out, n); throw AirError("bsn_link moved a fragment input the harness had linked"); }
  }
  void stage(VkPipelineShaderStageCreateInfo &s) { s.module = VK_NULL_HANDLE; s.pNext = &info; s.pName = side->entry; }
};

// One descriptor set of the plugin layout, from a stage's sidecar.
struct PluginSet {
  Device &d;
  VkDescriptorSetLayout layout{}; VkDescriptorPool pool{}; VkDescriptorSet set{};
  bool table = false;
  PluginSet(Device &device) : d(device) {}
  static bool bit(const uint64_t *m, unsigned i) { return (m[i >> 6] >> (i & 63)) & 1; }
  // storage: binding -> views (the harness's kernel storage images; a mip chain is an array of level views).
  void build(const bsn_sidecar *s, VkShaderStageFlags stages, const std::map<unsigned, Buffer> &buffers,
             const std::map<unsigned, VkImageView> &textures, const std::map<unsigned, VkSampler> &samplers,
             const std::map<unsigned, std::vector<VkImageView>> &storage = {}) {
    std::vector<VkDescriptorSetLayoutBinding> bindings;
    std::map<VkDescriptorType, uint32_t> counts;
    auto add = [&](uint32_t binding, VkDescriptorType type, uint32_t count) {
      bindings.push_back({binding, type, count, stages, nullptr}); counts[type] += count;
    };
    table = s && bit(s->slot_mask, BSN_SLOT_ADDRESS_TABLE);
    if (table) add(BSN_BINDING_ADDRESS_TABLE, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1);
    for (unsigned i = 0; s && i < BSN_SLOT_ADDRESS_TABLE; i++) {
      if (!bit(s->slot_mask, i)) continue;
      if (i < 32) throw AirError("container declares buffer binding " + std::to_string(i));
      if (i < 160) { if (!textures.count(i - 32)) throw AirError("container reads texture(" + std::to_string(i - 32) + ") the case does not bind"); add(i, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1); }
      else { if (!samplers.count(i - 160)) throw AirError("container reads sampler slot " + std::to_string(i - 160) + " the case does not bind"); add(i, VK_DESCRIPTOR_TYPE_SAMPLER, 1); }
    }
    for (unsigned j = 0; s && j < s->stex_hi; j++) {
      unsigned b = BSN_BINDING_STORAGE0 + j;
      if (!bit(s->declared[s->set], b)) continue;
      auto it = storage.find(b);
      if (it == storage.end()) throw AirError("container writes storage texture(" + std::to_string(j) + ") the case does not bind");
      add(b, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, it->second.size());
    }
    VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    li.bindingCount = bindings.size(); li.pBindings = bindings.data();
    check(vkCreateDescriptorSetLayout(d.device, &li, nullptr, &layout), "plugin set layout");
    std::vector<VkDescriptorPoolSize> sizes;
    for (auto [type, n] : counts) sizes.push_back({type, n});
    if (sizes.empty()) sizes.push_back({VK_DESCRIPTOR_TYPE_SAMPLER, 1});   // an empty set is still bound at its index
    VkDescriptorPoolCreateInfo pi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pi.maxSets = 1; pi.poolSizeCount = sizes.size(); pi.pPoolSizes = sizes.data();
    check(vkCreateDescriptorPool(d.device, &pi, nullptr, &pool), "plugin set pool");
    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorPool = pool; ai.descriptorSetCount = 1; ai.pSetLayouts = &layout;
    check(vkAllocateDescriptorSets(d.device, &ai, &set), "plugin set");
    for (auto &b : bindings) {
      VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
      w.dstSet = set; w.dstBinding = b.binding; w.descriptorCount = b.descriptorCount; w.descriptorType = b.descriptorType;
      VkDescriptorBufferInfo bi{}; std::vector<VkDescriptorImageInfo> ii;
      if (b.binding == BSN_BINDING_ADDRESS_TABLE) {
        // Entry n is buffer(n)'s address, as nvmtl_address_snapshot writes it; unbound entries stay zero.
        std::array<uint64_t, BSN_TABLE_ENTRIES> entries = {};
        for (auto &[slot, buffer] : buffers) if (slot < 32) entries[slot] = buffer.address;
        Buffer t = d.allocate(Bytes((uint8_t *)entries.data(), (uint8_t *)entries.data() + sizeof entries));
        bi = {t.buffer, 0, sizeof entries}; w.pBufferInfo = &bi;
      } else if (b.descriptorType == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE) {
        ii.push_back({VK_NULL_HANDLE, textures.at(b.binding - 32), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}); w.pImageInfo = ii.data();
      } else if (b.descriptorType == VK_DESCRIPTOR_TYPE_SAMPLER) {
        ii.push_back({samplers.at(b.binding - 160), VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED}); w.pImageInfo = ii.data();
      } else {
        for (auto view : storage.at(b.binding)) ii.push_back({VK_NULL_HANDLE, view, VK_IMAGE_LAYOUT_GENERAL});
        w.pImageInfo = ii.data();
      }
      vkUpdateDescriptorSets(d.device, 1, &w, 0, nullptr);
    }
  }
  ~PluginSet() {
    if (pool) vkDestroyDescriptorPool(d.device, pool, nullptr);
    if (layout) vkDestroyDescriptorSetLayout(d.device, layout, nullptr);
  }
};

// The 48-byte kernel dispatch push constants (nvmtl_vk_cmd_dispatch_threads) for one whole dispatch.
static std::array<uint32_t, 12> dispatchPushConstants(const uint32_t groups[3], const uint16_t local[3]) {
  return {groups[0] * local[0], groups[1] * local[1], groups[2] * local[2], 0, 0, 0, 0, 0, 0, groups[0], groups[1], groups[2]};
}
