// Coherent attachment emulation: ordered pixel interlock around storage-image
// reads/writes. These images are not also fixed-function color attachments.
struct GraphicsFetch {
  // Descriptor set of the emulated attachments: 1 under the test ABI, 2 under container ingress (the plugin layout
  // uses sets 0 and 1).
  unsigned dset=1;
  Device &d;bool active=false;unsigned count=1;VkDescriptorSetLayout layout{},empty{};VkDescriptorPool pool{};VkDescriptorSet set{};
  GraphicsFetch(Device &device):d(device){}
  void lower(AirFrontendResult &fs,const json::Object &test,bool shaderBlend=false) {
    active=fs.uses_fb_fetch;if(!active)return;
    if(!d.pixelInterlock || (test.getBoolean("blend").value_or(false) && !shaderBlend) || fs.writes_depth)
      throw AirError("Intel framebuffer interlock contract excludes blend/depth");
    auto *aux=test.getObject("auxiliary_target");auto *scalar=test.getObject("scalar_target");count=scalar?3:aux?2:1;
    unsigned auxMask=aux?unsigned(aux->getInteger("write_mask").value_or(15)):15;
    unsigned scalarMask=scalar?unsigned(scalar->getInteger("write_mask").value_or(1)):0;
    for(const auto &rt:fs.render_targets)if(rt.index<0 || unsigned(rt.index)>=count || (rt.comps!=4 && !(rt.index==2 && rt.comps==1)) || rt.base!="float")
      throw AirError("Intel framebuffer interlock requires configured float attachments");
    // AIR discard is NIR demote: later image stores are suppressed while
    // helper lanes still reach derivatives and the interlock release.
    auto *n=fs.nir;auto *impl=nir_shader_get_entrypoint(n);nir_builder b=nir_builder_create(impl);
    const pipe_format formats[]={test.getString("format")=="rgba16float"?PIPE_FORMAT_R16G16B16A16_FLOAT:PIPE_FORMAT_R8G8B8A8_UNORM,PIPE_FORMAT_R16G16B16A16_FLOAT,PIPE_FORMAT_R32_FLOAT};
    b.cursor=nir_before_impl(impl);
    nir_begin_invocation_interlock(&b);
    nir_scoped_memory_barrier(&b,SCOPE_DEVICE,NIR_MEMORY_ACQUIRE,nir_var_image);
    auto *position=nir_f2i32(&b,nir_load_frag_coord(&b));
    auto *coord=nir_vec4(&b,nir_channel(&b,position,0),nir_channel(&b,position,1),nir_imm_int(&b,0),nir_imm_int(&b,0));
    nir_deref_instr *derefs[3]={};
    for(unsigned i=0;i<count;i++){
      auto *image=nir_variable_create(n,nir_var_image,glsl_image_type(GLSL_SAMPLER_DIM_2D,false,GLSL_TYPE_FLOAT),"coherent_framebuffer");
      image->data.descriptor_set=dset;image->data.binding=i;image->data.image.format=formats[i];image->data.access=ACCESS_COHERENT;
      derefs[i]=nir_build_deref_var(&b,image);
    }
    auto load=[&](unsigned target){
      _nir_image_deref_load_indices indices{};indices.image_dim=GLSL_SAMPLER_DIM_2D;indices.format=formats[target];
      indices.access=ACCESS_COHERENT;indices.dest_type=nir_type_float32;
      return _nir_build_image_deref_load(&b,4,32,&derefs[target]->def,coord,nir_imm_int(&b,0),nir_imm_int(&b,0),indices);
    };
    nir_foreach_block(block,impl)nir_foreach_instr_safe(instr,block) {
      if(instr->type!=nir_instr_type_intrinsic)continue;auto *in=nir_instr_as_intrinsic(instr);
      if(in->intrinsic!=nir_intrinsic_load_deref && in->intrinsic!=nir_intrinsic_store_deref)continue;
      auto *original=nir_src_as_deref(in->src[0]);if(original->modes!=nir_var_shader_out)continue;
      auto *var=nir_deref_instr_get_variable(original);
      if(!var || var->data.location<FRAG_RESULT_DATA0 || unsigned(var->data.location-FRAG_RESULT_DATA0)>=count)throw AirError("Intel framebuffer output dereference");
      unsigned target=var->data.location-FRAG_RESULT_DATA0;
      b.cursor=nir_before_instr(instr);
      if(in->intrinsic==nir_intrinsic_load_deref) {
        if((in->def.num_components!=4 && !(target==2 && in->def.num_components==1)) || in->def.bit_size!=32)throw AirError("Intel framebuffer load type");
        auto *value=load(target);nir_def_replace(&in->def,in->def.num_components==1?nir_channel(&b,value,0):value);
      } else {
        if(nir_intrinsic_write_mask(in)!=((1u<<in->src[1].ssa->num_components)-1) || in->src[1].ssa->bit_size!=32)throw AirError("Intel framebuffer partial store unsupported");
        unsigned mask=target==2?scalarMask:target?auxMask:15;
        if(!mask){nir_instr_remove(instr);continue;}
        auto *value=in->src[1].ssa;
        if(target==2)value=nir_vec4(&b,nir_channel(&b,value,0),nir_imm_float(&b,0),nir_imm_float(&b,0),nir_imm_float(&b,1));
        if(target!=2 && mask!=15){auto *previous=load(target);nir_def *channels[4];
          for(unsigned c=0;c<4;c++)channels[c]=nir_channel(&b,(mask&(1u<<c))?value:previous,c);
          value=nir_vec(&b,channels,4);
        }
        _nir_image_deref_store_indices indices{};indices.image_dim=GLSL_SAMPLER_DIM_2D;indices.format=formats[target];
        indices.access=ACCESS_COHERENT;indices.src_type=nir_type_float32;
        _nir_build_image_deref_store(&b,&derefs[target]->def,coord,nir_imm_int(&b,0),value,nir_imm_int(&b,0),indices);
        nir_instr_remove(instr);
      }
    }
    b.cursor=nir_after_impl(impl);
    nir_scoped_memory_barrier(&b,SCOPE_DEVICE,NIR_MEMORY_RELEASE,nir_var_image);
    nir_end_invocation_interlock(&b);
    n->info.fs.pixel_interlock_ordered=true;
    nir_foreach_shader_out_variable(v,n){v->data.fb_fetch_output=false;}
    NIR_PASS(_,n,nir_opt_dce);
    NIR_PASS(_,n,nir_remove_dead_variables,nir_var_shader_out,nullptr);
    nir_shader_gather_info(n,impl);
    nir_validate_shader(n,"Intel ordered framebuffer image lowering");
  }
  void setup(VkImageView view,VkImageView auxiliary,VkImageView scalar) {
    if(!active)return;
    VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    check(vkCreateDescriptorSetLayout(d.device,&li,nullptr,&empty),"empty texture layout");
    VkDescriptorSetLayoutBinding bindings[3]={{0,VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,1,VK_SHADER_STAGE_FRAGMENT_BIT,nullptr},{1,VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,1,VK_SHADER_STAGE_FRAGMENT_BIT,nullptr},{2,VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,1,VK_SHADER_STAGE_FRAGMENT_BIT,nullptr}};
    li.bindingCount=count;li.pBindings=bindings;
    check(vkCreateDescriptorSetLayout(d.device,&li,nullptr,&layout),"framebuffer image layout");
    VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,count};VkDescriptorPoolCreateInfo pi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};pi.maxSets=1;pi.poolSizeCount=1;pi.pPoolSizes=&size;
    check(vkCreateDescriptorPool(d.device,&pi,nullptr,&pool),"framebuffer image pool");
    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};ai.descriptorPool=pool;ai.descriptorSetCount=1;ai.pSetLayouts=&layout;
    check(vkAllocateDescriptorSets(d.device,&ai,&set),"framebuffer image set");
    VkDescriptorImageInfo images[]={{VK_NULL_HANDLE,view,VK_IMAGE_LAYOUT_GENERAL},{VK_NULL_HANDLE,auxiliary,VK_IMAGE_LAYOUT_GENERAL},{VK_NULL_HANDLE,scalar,VK_IMAGE_LAYOUT_GENERAL}};
    VkWriteDescriptorSet writes[3]={};
    for(unsigned i=0;i<count;i++){auto &write=writes[i];write.sType=VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;write.dstSet=set;write.dstBinding=i;
      write.descriptorCount=1;write.descriptorType=VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;write.pImageInfo=&images[i];}
    vkUpdateDescriptorSets(d.device,count,writes,0,nullptr);
  }
  void initialize(VkCommandBuffer command,VkImage image,const VkClearValue &clear,VkBuffer initial,unsigned width,unsigned height) {
    if(!active)return;
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};b.srcQueueFamilyIndex=b.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;
    b.image=image;b.subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};b.oldLayout=VK_IMAGE_LAYOUT_UNDEFINED;b.newLayout=VK_IMAGE_LAYOUT_GENERAL;b.dstAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(command,VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,0,0,nullptr,0,nullptr,1,&b);
    if(initial){
      VkBufferImageCopy copy{};copy.imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};copy.imageExtent={width,height,1};
      vkCmdCopyBufferToImage(command,initial,image,VK_IMAGE_LAYOUT_GENERAL,1,&copy);
    }else vkCmdClearColorImage(command,image,VK_IMAGE_LAYOUT_GENERAL,&clear.color,1,&b.subresourceRange);
    b.oldLayout=VK_IMAGE_LAYOUT_GENERAL;b.srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;b.dstAccessMask=VK_ACCESS_SHADER_READ_BIT|VK_ACCESS_SHADER_WRITE_BIT;
    vkCmdPipelineBarrier(command,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,0,0,nullptr,0,nullptr,1,&b);
  }
  void readback(VkCommandBuffer command,VkImage image) {
    if(!active)return;
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};b.srcQueueFamilyIndex=b.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;
    b.image=image;b.subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};b.oldLayout=VK_IMAGE_LAYOUT_GENERAL;b.newLayout=VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    b.srcAccessMask=VK_ACCESS_SHADER_WRITE_BIT;b.dstAccessMask=VK_ACCESS_TRANSFER_READ_BIT;
    vkCmdPipelineBarrier(command,VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,0,0,nullptr,0,nullptr,1,&b);
  }
  ~GraphicsFetch(){if(pool)vkDestroyDescriptorPool(d.device,pool,nullptr);if(layout)vkDestroyDescriptorSetLayout(d.device,layout,nullptr);if(empty)vkDestroyDescriptorSetLayout(d.device,empty,nullptr);}
};
