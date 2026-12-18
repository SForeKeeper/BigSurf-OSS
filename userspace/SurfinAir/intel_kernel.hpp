// Listed storage images and the attachment copy of an implicit tile for Intel
// kernel cases (Core Animation shadow/blur kernels). Descriptor set 0, binding =
// storage slot; image loads/stores with that constant slot become derefs. A mip
// chain binds an array of per-level views; a store selects the element by its LOD.
#pragma once
struct KernelImages {
  struct Image {unsigned slot=0,w=0,h=0,bpp=0,levels=1;bool output=true,readable=false,swapRB=false;VkFormat vk{};pipe_format nir{};
    VkImage image{};VkDeviceMemory memory{};std::vector<VkImageView> views;Buffer upload{},download{};nir_variable *var=nullptr;
    VkExtent3D extent(unsigned level) const {return {std::max(1u,w>>level),std::max(1u,h>>level),1};}};
  // Set and binding base of the images: set 0 at their slot under the test ABI; under container ingress set 2 at 480 +
  // slot (sets 0 and 1 are the plugin layout's).
  unsigned dset=0,bindingBase=0;
  Device &d;std::vector<Image> images;VkDescriptorSetLayout layout{};VkDescriptorPool pool{};VkDescriptorSet set{};
  KernelImages(Device &device):d(device){}
  bool enabled() const {return !images.empty();}
  void add(const std::string &root,unsigned slot,const std::string &format,unsigned w,unsigned h,const std::vector<std::string> &inputs,bool output,bool readable) {
    Image i;i.slot=slot;i.w=w;i.h=h;i.output=output;i.readable=readable;i.levels=inputs.size();
    if(format=="rgba16float"){i.vk=VK_FORMAT_R16G16B16A16_SFLOAT;i.nir=PIPE_FORMAT_R16G16B16A16_FLOAT;i.bpp=8;}
    else if(format=="rgba8unorm"){i.vk=VK_FORMAT_R8G8B8A8_UNORM;i.nir=PIPE_FORMAT_R8G8B8A8_UNORM;i.bpp=4;}
    else if(format=="bgra8unorm"){i.vk=VK_FORMAT_B8G8R8A8_UNORM;i.nir=PIPE_FORMAT_B8G8R8A8_UNORM;i.bpp=4;}
    else throw AirError("Intel kernel storage image format");
    // ISL has no typed-read lowering for BGRA8; read/write BGRA8 images use an RGBA8
    // image over the same bytes with red and blue swapped at each access.
    if(readable && i.vk==VK_FORMAT_B8G8R8A8_UNORM){i.vk=VK_FORMAT_R8G8B8A8_UNORM;i.nir=PIPE_FORMAT_R8G8B8A8_UNORM;i.swapRB=true;}
    unsigned maxLevels=1;for(unsigned size=std::max(w,h);size>1;size>>=1)maxLevels++;
    if(slot>=16 || !w || !h || !i.levels || i.levels>maxLevels)throw AirError("Intel kernel storage image slot/extent/levels");
    if(readable && i.levels>1)throw AirError("Intel kernel read_write mip chain");
    for(auto &other:images)if(other.slot==slot)throw AirError("Intel kernel storage image slot duplicate");
    Bytes data;
    for(unsigned level=0;level<i.levels;level++) {
      auto bytes=read(root+"/"+inputs[level]);auto e=i.extent(level);
      if(bytes.size()!=size_t(e.width)*e.height*i.bpp)throw AirError("Intel kernel storage image extent");
      data.insert(data.end(),bytes.begin(),bytes.end());
    }
    i.upload=d.allocate(data);i.download=d.allocate(Bytes(data.size()));
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};ci.imageType=VK_IMAGE_TYPE_2D;ci.format=i.vk;ci.extent={w,h,1};ci.mipLevels=i.levels;ci.arrayLayers=1;
    ci.samples=VK_SAMPLE_COUNT_1_BIT;ci.tiling=VK_IMAGE_TILING_OPTIMAL;ci.usage=VK_IMAGE_USAGE_STORAGE_BIT|VK_IMAGE_USAGE_TRANSFER_SRC_BIT|VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    check(vkCreateImage(d.device,&ci,nullptr,&i.image),"kernel storage image");
    VkMemoryRequirements req;vkGetImageMemoryRequirements(d.device,i.image,&req);
    VkPhysicalDeviceMemoryProperties properties;vkGetPhysicalDeviceMemoryProperties(d.physical,&properties);
    uint32_t type=UINT32_MAX;for(uint32_t t=0;t<properties.memoryTypeCount;t++)if(req.memoryTypeBits&(1u<<t)){type=t;break;}
    if(type==UINT32_MAX)throw AirError("kernel image memory type");
    VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};allocation.allocationSize=req.size;allocation.memoryTypeIndex=type;
    check(vkAllocateMemory(d.device,&allocation,nullptr,&i.memory),"kernel image memory");check(vkBindImageMemory(d.device,i.image,i.memory,0),"kernel image bind");
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};vi.image=i.image;vi.viewType=VK_IMAGE_VIEW_TYPE_2D;vi.format=i.vk;
    for(unsigned level=0;level<i.levels;level++) {
      vi.subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,level,1,0,1};i.views.emplace_back();check(vkCreateImageView(d.device,&vi,nullptr,&i.views.back()),"kernel image view");
    }
    images.push_back(i);
  }
  // Container ingress stores the frontend's texel as the plugin's pipeline does (its bit size and type reach ANV);
  // the direct-NIR evaluation widens it to float32 for the bound format.
  static nir_def *storeValue(nir_builder &b,nir_intrinsic_instr *in){return containerIngress()?in->src[3].ssa:nir_f2f32(&b,in->src[3].ssa);}
  static nir_alu_type storeType(nir_intrinsic_instr *in){return containerIngress()?nir_intrinsic_src_type(in):nir_type_float32;}
  // ... into a write-only image declared without a format (the plugin's storage textures 480+n).
  template<class I> static pipe_format storeFormat(const I &i){return containerIngress() && !i.readable?PIPE_FORMAT_NONE:i.nir;}
  void setup(const std::string &root,const json::Object &test,const ImplicitTile &tile,AirFrontendResult &shader) {
    if(auto *list=test.getArray("storage_images"))for(auto &value:*list){auto &spec=*value.getAsObject();
      std::vector<std::string> inputs{text(spec,"input")};
      if(auto *mips=spec.getArray("mip_inputs"))for(auto &v:*mips){auto path=v.getAsString();if(!path)throw AirError("Intel kernel storage mip input");inputs.push_back(path->str());}
      add(root,number(spec,"slot"),text(spec,"format"),number(spec,"width"),number(spec,"height"),inputs,true,
          spec.getString("access").value_or("write")=="read_write");}
    if(tile.attachment)add(root,tile.slot,"rgba16float",tile.attachmentWidth,tile.attachmentHeight,{tile.input},false,true);
    if(images.empty())return;
    std::vector<VkDescriptorSetLayoutBinding> bindings;
    uint32_t descriptors=0;
    for(auto &i:images){bindings.push_back({i.slot+bindingBase,VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,i.levels,VK_SHADER_STAGE_COMPUTE_BIT,nullptr});descriptors+=i.levels;}
    VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};li.bindingCount=bindings.size();li.pBindings=bindings.data();
    check(vkCreateDescriptorSetLayout(d.device,&li,nullptr,&layout),"kernel image layout");
    VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,descriptors};VkDescriptorPoolCreateInfo pi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pi.maxSets=1;pi.poolSizeCount=1;pi.pPoolSizes=&size;check(vkCreateDescriptorPool(d.device,&pi,nullptr,&pool),"kernel image pool");
    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};ai.descriptorPool=pool;ai.descriptorSetCount=1;ai.pSetLayouts=&layout;
    check(vkAllocateDescriptorSets(d.device,&ai,&set),"kernel image descriptor");
    auto *n=shader.nir;
    for(auto &i:images) {
      std::vector<VkDescriptorImageInfo> ii;for(auto view:i.views)ii.push_back({VK_NULL_HANDLE,view,VK_IMAGE_LAYOUT_GENERAL});
      VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
      write.dstSet=set;write.dstBinding=i.slot+bindingBase;write.descriptorCount=i.levels;write.descriptorType=VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;write.pImageInfo=ii.data();
      vkUpdateDescriptorSets(d.device,1,&write,0,nullptr);
      auto *type=glsl_image_type(GLSL_SAMPLER_DIM_2D,false,GLSL_TYPE_FLOAT);
      i.var=nir_variable_create(n,nir_var_image,i.levels>1?glsl_array_type(type,i.levels,0):type,"kernel_image");
      i.var->data.descriptor_set=dset;i.var->data.binding=i.slot+bindingBase;i.var->data.image.format=storeFormat(i);
      i.var->data.access=i.readable?ACCESS_COHERENT:ACCESS_NON_READABLE;
    }
    NIR_PASS(_,n,nir_lower_fp16_casts,nir_lower_fp16_rtz);NIR_PASS(_,n,nir_opt_constant_folding);
    nir_foreach_function_impl(impl,n) {
      nir_builder b=nir_builder_create(impl);
      nir_foreach_block(block,impl)nir_foreach_instr_safe(instr,block) {
        if(instr->type!=nir_instr_type_intrinsic)continue;auto *in=nir_instr_as_intrinsic(instr);
        bool store=in->intrinsic==nir_intrinsic_image_store,load=in->intrinsic==nir_intrinsic_image_load,size=in->intrinsic==nir_intrinsic_image_size;
        if(!store && !load && !size)continue;
        if(!nir_src_is_const(in->src[0]))throw AirError("Intel kernel image index");
        unsigned slot=nir_src_as_uint(in->src[0]);
        auto it=std::find_if(images.begin(),images.end(),[&](const Image &i){return i.slot==slot;});
        if(it==images.end())throw AirError("Intel kernel image binding missing");
        unsigned lod=store?4:size?1:3;
        bool chainStore=store && it->levels>1;
        if(!chainStore && (!nir_src_is_const(in->src[lod]) || nir_src_as_uint(in->src[lod])!=0))throw AirError("Intel kernel image requires mip zero");
        b.cursor=nir_before_instr(instr);auto *deref=nir_build_deref_var(&b,it->var);
        if(chainStore) {
          // Same per-level expansion as lowerStorageImageMips, over the array of level views.
          _nir_image_deref_store_indices ix{};ix.image_dim=GLSL_SAMPLER_DIM_2D;ix.format=storeFormat(*it);ix.access=ACCESS_NON_READABLE;ix.src_type=storeType(in);
          auto *value=storeValue(b,in);bool constant=nir_src_is_const(in->src[4]);
          if(constant && nir_src_as_uint(in->src[4])>=it->levels)throw AirError("Intel kernel image mip outside chain");
          for(unsigned level=0;level<it->levels;level++) {
            if(constant && level!=nir_src_as_uint(in->src[4]))continue;
            if(!constant)nir_push_if(&b,nir_ieq_imm(&b,in->src[4].ssa,level));
            _nir_build_image_deref_store(&b,&nir_build_deref_array_imm(&b,deref,level)->def,in->src[1].ssa,nir_imm_int(&b,0),value,nir_imm_int(&b,0),ix);
            if(!constant)nir_pop_if(&b,nullptr);
          }
          nir_instr_remove(instr);continue;
        }
        if(it->levels>1)deref=nir_build_deref_array_imm(&b,deref,0);
        if(size) {
          _nir_image_deref_size_indices ix{};ix.image_dim=GLSL_SAMPLER_DIM_2D;ix.format=it->nir;
          nir_def_rewrite_uses(&in->def,_nir_build_image_deref_size(&b,in->def.num_components,32,&deref->def,nir_imm_int(&b,0),ix));
        } else if(store) {
          _nir_image_deref_store_indices ix{};ix.image_dim=GLSL_SAMPLER_DIM_2D;ix.format=storeFormat(*it);ix.access=it->readable?ACCESS_COHERENT:ACCESS_NON_READABLE;ix.src_type=storeType(in);
          auto *value=storeValue(b,in);if(it->swapRB)value=nir_swizzle(&b,value,(unsigned[]){2,1,0,3},4);
          _nir_build_image_deref_store(&b,&deref->def,in->src[1].ssa,nir_imm_int(&b,0),value,nir_imm_int(&b,0),ix);
        } else {
          if(!it->readable)throw AirError("Intel kernel load from write-only image");
          _nir_image_deref_load_indices ix{};ix.image_dim=GLSL_SAMPLER_DIM_2D;ix.format=it->nir;ix.access=ACCESS_COHERENT;ix.dest_type=nir_type_float32;
          auto *value=_nir_build_image_deref_load(&b,4,32,&deref->def,in->src[1].ssa,nir_imm_int(&b,0),nir_imm_int(&b,0),ix);
          if(it->swapRB)value=nir_swizzle(&b,value,(unsigned[]){2,1,0,3},4);
          nir_def_rewrite_uses(&in->def,value);
        }
        nir_instr_remove(instr);
      }
    }
    nir_metadata_invalidate(n);nir_validate_shader(n,"Intel kernel images");n->info.num_images=0;
  }
  // Levels are packed in the staging buffers one after another, level 0 first.
  std::vector<VkBufferImageCopy> levelCopies(const Image &i) const {
    std::vector<VkBufferImageCopy> copies;VkDeviceSize offset=0;
    for(unsigned level=0;level<i.levels;level++) {
      VkBufferImageCopy copy{};copy.bufferOffset=offset;copy.imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,level,0,1};copy.imageExtent=i.extent(level);
      copies.push_back(copy);offset+=VkDeviceSize(copy.imageExtent.width)*copy.imageExtent.height*i.bpp;
    }
    return copies;
  }
  void barrier(VkCommandBuffer command,VkImage image,VkImageLayout from,VkImageLayout to,VkAccessFlags src,VkAccessFlags dst,VkPipelineStageFlags a,VkPipelineStageFlags z) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};b.srcAccessMask=src;b.dstAccessMask=dst;b.oldLayout=from;b.newLayout=to;
    b.srcQueueFamilyIndex=b.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;b.image=image;b.subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,VK_REMAINING_MIP_LEVELS,0,1};
    vkCmdPipelineBarrier(command,a,z,0,0,nullptr,0,nullptr,1,&b);
  }
  void before(VkCommandBuffer command,VkPipelineLayout pipelineLayout) {
    if(images.empty())return;
    for(auto &i:images) {
      auto copies=levelCopies(i);
      barrier(command,i.image,VK_IMAGE_LAYOUT_UNDEFINED,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,0,VK_ACCESS_TRANSFER_WRITE_BIT,VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT);
      vkCmdCopyBufferToImage(command,i.upload.buffer,i.image,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,copies.size(),copies.data());
      barrier(command,i.image,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,VK_IMAGE_LAYOUT_GENERAL,VK_ACCESS_TRANSFER_WRITE_BIT,
              VK_ACCESS_SHADER_READ_BIT|VK_ACCESS_SHADER_WRITE_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    }
    vkCmdBindDescriptorSets(command,VK_PIPELINE_BIND_POINT_COMPUTE,pipelineLayout,dset,1,&set,0,nullptr);
  }
  void after(VkCommandBuffer command) {
    for(auto &i:images)if(i.output) {
      auto copies=levelCopies(i);
      barrier(command,i.image,VK_IMAGE_LAYOUT_GENERAL,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,VK_ACCESS_SHADER_WRITE_BIT,VK_ACCESS_TRANSFER_READ_BIT,
              VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT);
      vkCmdCopyImageToBuffer(command,i.image,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,i.download.buffer,copies.size(),copies.data());
    }
    VkMemoryBarrier host{VK_STRUCTURE_TYPE_MEMORY_BARRIER};host.srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;host.dstAccessMask=VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(command,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_HOST_BIT,0,1,&host,0,nullptr,0,nullptr);
  }
  Bytes outputs() const {
    Bytes result;for(auto &i:images)if(i.output)result.insert(result.end(),(uint8_t *)i.download.mapped,(uint8_t *)i.download.mapped+i.download.size);
    return result;
  }
  ~KernelImages() {
    if(pool)vkDestroyDescriptorPool(d.device,pool,nullptr);if(layout)vkDestroyDescriptorSetLayout(d.device,layout,nullptr);
    for(auto &i:images){for(auto view:i.views)vkDestroyImageView(d.device,view,nullptr);if(i.image)vkDestroyImage(d.device,i.image,nullptr);if(i.memory)vkFreeMemory(d.device,i.memory,nullptr);}
  }
};
