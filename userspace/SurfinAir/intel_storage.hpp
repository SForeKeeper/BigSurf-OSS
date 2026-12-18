// Compute writable-texture execution for declared N3 storage-image cases.
#include "storage_image_lowering.hpp"
struct ComputeStorageImage {
  unsigned dset=0;   // 2 under container ingress (sets 0 and 1 are the plugin layout's)
  bool readWrite=false;
  Device &d;unsigned slot=0,w=0,h=0,levels=0;VkImage image{};VkDeviceMemory memory{};std::vector<VkImageView> views;std::vector<VkBufferImageCopy> copies;
  VkDescriptorSetLayout layout{};VkDescriptorPool pool{};VkDescriptorSet set{};Buffer upload{},output{};
  ComputeStorageImage(Device &device):d(device){}
  void setup(const std::string &root,const json::Object &test,AirFrontendResult &shader) {
    auto *spec=test.getObject("storage_image");if(!spec)return;
    readWrite=test.getObject("implicit_tile")!=nullptr;
    VkFormat vkFormat;pipe_format nirFormat;unsigned bpp;
    if(spec->getString("format")=="rgba16float"){vkFormat=VK_FORMAT_R16G16B16A16_SFLOAT;nirFormat=PIPE_FORMAT_R16G16B16A16_FLOAT;bpp=8;}
    else if(spec->getString("format")=="rgba32float"){vkFormat=VK_FORMAT_R32G32B32A32_SFLOAT;nirFormat=PIPE_FORMAT_R32G32B32A32_FLOAT;bpp=16;}
    else if(spec->getString("format")=="rgba8unorm"){vkFormat=VK_FORMAT_R8G8B8A8_UNORM;nirFormat=PIPE_FORMAT_R8G8B8A8_UNORM;bpp=4;}
    else throw AirError("Intel storage image format");
    // Container ingress stores the frontend's texel (its bit size) into a write-only image declared without a format,
    // as the plugin's storage textures 480+n are; the direct-NIR evaluation widens it for the bound format.
    const bool keep=containerIngress();const pipe_format storeFormat=keep && !readWrite?PIPE_FORMAT_NONE:nirFormat;
    slot=number(*spec,"slot");w=number(*spec,"width");h=number(*spec,"height");
    std::vector<std::string> inputs={text(*spec,"input")};
    if(auto *mips=spec->getArray("mip_inputs"))for(auto &v:*mips){auto path=v.getAsString();if(!path)throw AirError("Intel storage mip input");inputs.push_back(path->str());}
    levels=inputs.size();unsigned maxLevels=1;for(unsigned size=std::max(w,h);size>1;size>>=1)maxLevels++;
    if(!w || !h || levels>maxLevels || slot+levels>16 || levels>d.properties.limits.maxPerStageDescriptorStorageImages)throw AirError("Intel storage image extent/levels/slot");
    Bytes bytes;
    for(unsigned level=0;level<levels;level++) {
      unsigned lw=std::max(1u,w>>level),lh=std::max(1u,h>>level);auto data=read(root+"/"+inputs[level]);
      if(data.size()!=size_t(lw)*lh*bpp)throw AirError("Intel storage image bytes");
      VkBufferImageCopy copy{};copy.bufferOffset=bytes.size();copy.imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,level,0,1};copy.imageExtent={lw,lh,1};copies.push_back(copy);
      bytes.insert(bytes.end(),data.begin(),data.end());
    }
    upload=d.allocate(bytes);output=d.allocate(Bytes(bytes.size()));
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};ci.imageType=VK_IMAGE_TYPE_2D;ci.format=vkFormat;
    ci.extent={w,h,1};ci.mipLevels=levels;ci.arrayLayers=1;ci.samples=VK_SAMPLE_COUNT_1_BIT;ci.tiling=VK_IMAGE_TILING_OPTIMAL;
    ci.usage=VK_IMAGE_USAGE_STORAGE_BIT|VK_IMAGE_USAGE_TRANSFER_SRC_BIT|VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    check(vkCreateImage(d.device,&ci,nullptr,&image),"compute storage image");
    VkMemoryRequirements req;vkGetImageMemoryRequirements(d.device,image,&req);
    VkPhysicalDeviceMemoryProperties properties;vkGetPhysicalDeviceMemoryProperties(d.physical,&properties);
    uint32_t type=UINT32_MAX;for(uint32_t i=0;i<properties.memoryTypeCount;i++)if(req.memoryTypeBits&(1u<<i)){type=i;break;}
    if(type==UINT32_MAX)throw AirError("compute image memory type");
    VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};allocation.allocationSize=req.size;allocation.memoryTypeIndex=type;
    check(vkAllocateMemory(d.device,&allocation,nullptr,&memory),"compute image memory");
    check(vkBindImageMemory(d.device,image,memory,0),"compute image bind");
    std::vector<VkDescriptorSetLayoutBinding> bindings;views.resize(levels);
    for(unsigned level=0;level<levels;level++) {
      VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};vi.image=image;vi.viewType=VK_IMAGE_VIEW_TYPE_2D;vi.format=ci.format;
      vi.subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,level,1,0,1};check(vkCreateImageView(d.device,&vi,nullptr,&views[level]),"compute image view");
      bindings.push_back({slot+level,VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,1,VK_SHADER_STAGE_COMPUTE_BIT,nullptr});
    }
    VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};li.bindingCount=bindings.size();li.pBindings=bindings.data();
    check(vkCreateDescriptorSetLayout(d.device,&li,nullptr,&layout),"compute image descriptor layout");
    VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,levels};VkDescriptorPoolCreateInfo pi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pi.maxSets=1;pi.poolSizeCount=1;pi.pPoolSizes=&size;check(vkCreateDescriptorPool(d.device,&pi,nullptr,&pool),"compute image pool");
    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};ai.descriptorPool=pool;ai.descriptorSetCount=1;ai.pSetLayouts=&layout;
    check(vkAllocateDescriptorSets(d.device,&ai,&set),"compute image descriptor");
    std::vector<nir_variable *> variables;auto *n=shader.nir;
    for(unsigned level=0;level<levels;level++) {
      VkDescriptorImageInfo ii{VK_NULL_HANDLE,views[level],VK_IMAGE_LAYOUT_GENERAL};VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
      write.dstSet=set;write.dstBinding=slot+level;write.descriptorCount=1;write.descriptorType=VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;write.pImageInfo=&ii;
      vkUpdateDescriptorSets(d.device,1,&write,0,nullptr);
      auto *variable=nir_variable_create(n,nir_var_image,glsl_image_type(GLSL_SAMPLER_DIM_2D,false,GLSL_TYPE_FLOAT),"storage_mip");
      variable->data.descriptor_set=dset;variable->data.binding=slot+level;variable->data.image.format=storeFormat;variable->data.access=readWrite?ACCESS_COHERENT:ACCESS_NON_READABLE;variables.push_back(variable);
    }
    lowerStorageImageMips(shader,slot,levels,[&](nir_builder &b,unsigned level,nir_def *coord,nir_def *value) {
      auto *deref=nir_build_deref_var(&b,variables[level]);
      _nir_image_deref_store_indices ix{};ix.image_dim=GLSL_SAMPLER_DIM_2D;ix.format=storeFormat;
      ix.access=readWrite?ACCESS_COHERENT:ACCESS_NON_READABLE;ix.src_type=(nir_alu_type)(nir_type_float|value->bit_size);
      _nir_build_image_deref_store(&b,&deref->def,coord,nir_imm_int(&b,0),value,nir_imm_int(&b,0),ix);
    },false,keep);
    if(readWrite) {
      nir_foreach_function_impl(impl,n) {
        nir_builder b=nir_builder_create(impl);
        nir_foreach_block(block,impl)nir_foreach_instr_safe(instr,block) {
          if(instr->type!=nir_instr_type_intrinsic)continue;
          auto *in=nir_instr_as_intrinsic(instr);if(in->intrinsic!=nir_intrinsic_image_load)continue;
          if(!nir_src_is_const(in->src[0]) || nir_src_as_uint(in->src[0])!=slot ||
             !nir_src_is_const(in->src[3]) || nir_src_as_uint(in->src[3])!=0)
            throw AirError("implicit tile attachment image load binding/mip");
          b.cursor=nir_before_instr(instr);auto *deref=nir_build_deref_var(&b,variables[0]);
          _nir_image_deref_load_indices ix{};ix.image_dim=GLSL_SAMPLER_DIM_2D;ix.format=nirFormat;
          ix.access=ACCESS_COHERENT;ix.dest_type=nir_type_float32;
          auto *value=_nir_build_image_deref_load(&b,4,32,&deref->def,in->src[1].ssa,in->src[2].ssa,in->src[3].ssa,ix);
          nir_def_rewrite_uses(&in->def,value);nir_instr_remove(instr);
        }
      }
      nir_metadata_invalidate(n);nir_validate_shader(n,"implicit attachment loads");
    }
    n->info.num_images=levels;
  }

  void transition(VkCommandBuffer command,VkImageLayout oldLayout,VkImageLayout newLayout,VkAccessFlags src,VkAccessFlags dst,VkPipelineStageFlags from,VkPipelineStageFlags to) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};b.srcAccessMask=src;b.dstAccessMask=dst;b.oldLayout=oldLayout;b.newLayout=newLayout;
    b.srcQueueFamilyIndex=b.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;b.image=image;b.subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,levels,0,1};
    vkCmdPipelineBarrier(command,from,to,0,0,nullptr,0,nullptr,1,&b);
  }
  void before(VkCommandBuffer command,VkPipelineLayout pipelineLayout) {
    if(!image)return;
    transition(command,VK_IMAGE_LAYOUT_UNDEFINED,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,0,VK_ACCESS_TRANSFER_WRITE_BIT,VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT);
    vkCmdCopyBufferToImage(command,upload.buffer,image,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,copies.size(),copies.data());
    transition(command,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,VK_IMAGE_LAYOUT_GENERAL,VK_ACCESS_TRANSFER_WRITE_BIT,VK_ACCESS_SHADER_WRITE_BIT|(readWrite?VK_ACCESS_SHADER_READ_BIT:0),VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    vkCmdBindDescriptorSets(command,VK_PIPELINE_BIND_POINT_COMPUTE,pipelineLayout,dset,1,&set,0,nullptr);
  }
  void after(VkCommandBuffer command) {
    if(!image)return;
    transition(command,VK_IMAGE_LAYOUT_GENERAL,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,VK_ACCESS_SHADER_WRITE_BIT|VK_ACCESS_TRANSFER_WRITE_BIT,VK_ACCESS_TRANSFER_READ_BIT,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT|VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT);
    vkCmdCopyImageToBuffer(command,image,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,output.buffer,copies.size(),copies.data());
    VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};barrier.srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;barrier.dstAccessMask=VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(command,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_HOST_BIT,0,1,&barrier,0,nullptr,0,nullptr);
  }
  ~ComputeStorageImage() {
    if(pool)vkDestroyDescriptorPool(d.device,pool,nullptr);if(layout)vkDestroyDescriptorSetLayout(d.device,layout,nullptr);
    for(auto view:views)if(view)vkDestroyImageView(d.device,view,nullptr);if(image)vkDestroyImage(d.device,image,nullptr);if(memory)vkFreeMemory(d.device,memory,nullptr);
  }
};
