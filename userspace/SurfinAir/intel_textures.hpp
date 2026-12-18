// Vulkan sampled-image/sampler resources for the standalone graphics harness.
#include "sampling_profile.hpp"
#include "pixel_sampler_case.hpp"
struct GraphicsTextures {
  Device &d;
  struct Image {VkImage image{};VkDeviceMemory memory{};VkImageView view{};Buffer upload{};std::vector<VkBufferImageCopy> copies;unsigned width=0,height=0,layers=1;bool array=false;glsl_base_type baseType=GLSL_TYPE_FLOAT;glsl_sampler_dim dim=GLSL_SAMPLER_DIM_2D;VkImageAspectFlags aspect=VK_IMAGE_ASPECT_COLOR_BIT;};
  std::map<unsigned,Image> images;
  VkDescriptorSetLayout layout{};VkDescriptorPool pool{};VkDescriptorSet set{};
  // Graphics use set 0 in the fragment stage; compute kernel cases use set 1 beside storage images.
  // plugin: container ingress binds the views and samplers in the plugin layout; no set and no NIR lowering here.
  bool plugin=false;
  unsigned descriptorSet=0;VkShaderStageFlags stages=VK_SHADER_STAGE_FRAGMENT_BIT;VkPipelineStageFlags pipelineStage=VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
  std::map<unsigned,VkSampler> samplers;

  GraphicsTextures(Device &device):d(device){}
  void setup(const std::string &root,const json::Object &test,AirFrontendResult &fs) {
    lowerSamplingProfile(fs,test);
    std::vector<const json::Object *> specs;
    if(auto *list=test.getArray("textures"))for(auto &v:*list)specs.push_back(v.getAsObject());
    else if(auto *single=test.getObject("texture"))specs.push_back(single);
    for(auto *spec:specs) {
    unsigned width,height,textureSlot;
    width=number(*spec,"width");height=number(*spec,"height");textureSlot=number(*spec,"slot");
    if(!width || !height || textureSlot>=16 || images.count(textureSlot))throw AirError("Intel sampled texture contract");
    auto &resource=images[textureSlot];resource.width=width;resource.height=height;
    auto &image=resource.image;auto &memory=resource.memory;auto &view=resource.view;auto &upload=resource.upload;
    VkFormat format;unsigned bpp=4;
    if(text(*spec,"format")=="rgba8unorm")format=VK_FORMAT_R8G8B8A8_UNORM;
    else if(text(*spec,"format")=="bgra8unorm")format=VK_FORMAT_B8G8R8A8_UNORM;
    else if(text(*spec,"format")=="rgba16float"){format=VK_FORMAT_R16G16B16A16_SFLOAT;bpp=8;}
    else if(text(*spec,"format")=="rgba8uint"){format=VK_FORMAT_R8G8B8A8_UINT;bpp=4;resource.baseType=GLSL_TYPE_UINT;}
    else if(text(*spec,"format")=="rgba16uint"){format=VK_FORMAT_R16G16B16A16_UINT;bpp=8;resource.baseType=GLSL_TYPE_UINT;}
    else if(text(*spec,"format")=="rgba32uint"){format=VK_FORMAT_R32G32B32A32_UINT;bpp=16;resource.baseType=GLSL_TYPE_UINT;}
    else if(text(*spec,"format")=="depth32float"){format=VK_FORMAT_D32_SFLOAT;bpp=4;resource.aspect=VK_IMAGE_ASPECT_DEPTH_BIT;}
    else throw AirError("Intel sampled texture format");
    if(auto type=spec->getString("type")){if(*type=="3d")resource.dim=GLSL_SAMPLER_DIM_3D;else if(*type=="1d" || *type=="1d-array"){resource.dim=GLSL_SAMPLER_DIM_1D;resource.array=*type=="1d-array";}
      else if(*type=="2d-array")resource.array=true;else if(*type=="cube")resource.dim=GLSL_SAMPLER_DIM_CUBE;else if(*type!="2d")throw AirError("Intel sampled texture type");}
    unsigned depth=spec->get("depth")?number(*spec,"depth"):1;
    resource.layers=spec->get("layers")?number(*spec,"layers"):1;
    bool cube=resource.dim==GLSL_SAMPLER_DIM_CUBE;
    // A cube's six faces are its layers (+X -X +Y -Y +Z -Z) in the input.
    if(!resource.layers || (!resource.array && !cube && resource.layers!=1) || (cube && (resource.layers!=6 || width!=height)) || (resource.dim==GLSL_SAMPLER_DIM_1D && height!=1))throw AirError("Intel texture array shape");
    if(!depth || (resource.dim!=GLSL_SAMPLER_DIM_3D && depth!=1))throw AirError("Intel texture depth");
    std::vector<std::string> mipInputs{text(*spec,"input")};
    if(auto *mips=spec->getArray("mip_inputs"))for(auto &v:*mips){auto name=v.getAsString();if(!name)throw AirError("Intel mip input");mipInputs.push_back(name->str());}
    unsigned maxLevels=1;for(unsigned size=std::max({width,height,depth});size>1;size>>=1)++maxLevels;
    if(resource.dim==GLSL_SAMPLER_DIM_1D)maxLevels=1;
    if(mipInputs.size()>maxLevels)throw AirError("Intel texture mip count");
    Bytes bytes;
    for(unsigned level=0;level<mipInputs.size();++level){
      unsigned lw=std::max(1u,width>>level),lh=std::max(1u,height>>level),ld=std::max(1u,depth>>level);
      auto data=read(root+"/"+mipInputs[level]);if(data.size()!=size_t(lw)*lh*ld*resource.layers*bpp)throw AirError("Intel texture byte extent");
      VkBufferImageCopy copy{};copy.bufferOffset=bytes.size();copy.imageSubresource={resource.aspect,level,0,resource.layers};copy.imageExtent={lw,lh,ld};
      resource.copies.push_back(copy);bytes.insert(bytes.end(),data.begin(),data.end());
    }
    upload=d.allocate(bytes);
    VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};info.imageType=resource.dim==GLSL_SAMPLER_DIM_3D?VK_IMAGE_TYPE_3D:resource.dim==GLSL_SAMPLER_DIM_1D?VK_IMAGE_TYPE_1D:VK_IMAGE_TYPE_2D;info.format=format;
    info.extent={width,height,depth};info.mipLevels=mipInputs.size();info.arrayLayers=resource.layers;info.samples=VK_SAMPLE_COUNT_1_BIT;
    info.tiling=VK_IMAGE_TILING_OPTIMAL;info.usage=VK_IMAGE_USAGE_SAMPLED_BIT|VK_IMAGE_USAGE_TRANSFER_DST_BIT;if(cube)info.flags=VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    check(vkCreateImage(d.device,&info,nullptr,&image),"sampled image");
    VkMemoryRequirements req;vkGetImageMemoryRequirements(d.device,image,&req);
    VkPhysicalDeviceMemoryProperties mp;vkGetPhysicalDeviceMemoryProperties(d.physical,&mp);
    unsigned type=0;while(type<mp.memoryTypeCount && !(req.memoryTypeBits&(1u<<type)))type++;
    if(type==mp.memoryTypeCount)throw AirError("sampled image memory type");
    VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};alloc.allocationSize=req.size;alloc.memoryTypeIndex=type;
    check(vkAllocateMemory(d.device,&alloc,nullptr,&memory),"sampled image memory");check(vkBindImageMemory(d.device,image,memory,0),"sampled image bind");
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};vi.image=image;vi.viewType=resource.dim==GLSL_SAMPLER_DIM_3D?VK_IMAGE_VIEW_TYPE_3D:resource.dim==GLSL_SAMPLER_DIM_1D?(resource.array?VK_IMAGE_VIEW_TYPE_1D_ARRAY:VK_IMAGE_VIEW_TYPE_1D):cube?VK_IMAGE_VIEW_TYPE_CUBE:resource.array?VK_IMAGE_VIEW_TYPE_2D_ARRAY:VK_IMAGE_VIEW_TYPE_2D;vi.format=info.format;
    vi.subresourceRange={resource.aspect,0,unsigned(mipInputs.size()),0,resource.layers};check(vkCreateImageView(d.device,&vi,nullptr,&view),"sampled image view");
    }
    for(const auto &binding:fs.bindings)if(binding.used && binding.kind=="texture" && !images.count(binding.slot))throw AirError("missing Intel graphics texture");
    for(const auto &binding:fs.bindings)if(binding.used && (binding.kind=="sampler" || binding.kind=="constexpr_sampler")) {
      unsigned slot=binding.slot;if(slot>=16)throw AirError("Intel sampler slot");
      AirSampler s;VkCompareOp compareOp=VK_COMPARE_OP_MAX_ENUM;
      if(binding.kind=="constexpr_sampler")s=binding.sampler;
      else {
        const json::Object *spec=nullptr;
        if(auto *list=test.getArray("samplers")){for(auto &value:*list){auto *candidate=value.getAsObject();if(number(*candidate,"slot")==slot){if(spec)throw AirError("Intel duplicate sampler slot");spec=candidate;}}}
        else if(auto *single=test.getObject("texture"))if(single->getInteger("sampler_slot")==slot)spec=single;
        AirSampler pixel;
        if(spec && casePixelSampler(*spec,pixel)) {   // the shader fetches its texels (lowerCasePixelSamplers); a plain sampler stands in
          VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};si.magFilter=si.minFilter=VK_FILTER_NEAREST;si.mipmapMode=VK_SAMPLER_MIPMAP_MODE_NEAREST;
          si.addressModeU=si.addressModeV=si.addressModeW=VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
          VkSampler sampler;check(vkCreateSampler(d.device,&si,nullptr,&sampler),"sampler");samplers[slot]=sampler;
          continue;
        }
        if(!spec || (text(*spec,"filter")!="nearest" && text(*spec,"filter")!="linear") || text(*spec,"address")!="clamp-to-edge" || !spec->getBoolean("normalized_coordinates").value_or(false))
          throw AirError("Intel explicit sampler contract");
        s.address[0]=s.address[1]=s.address[2]=1;s.min_linear=s.mag_linear=text(*spec,"filter")=="linear";
        auto mip=spec->getString("mip_filter").value_or("none");
        if(mip!="none" && mip!="nearest" && mip!="linear")throw AirError("Intel explicit mip filter");
        s.mip_filter=mip=="none"?0:mip=="nearest"?1:2;
        s.min_lod=spec->getNumber("min_lod").value_or(0);s.max_lod=spec->getNumber("max_lod").value_or(1000);
        if(!std::isfinite(s.min_lod) || !std::isfinite(s.max_lod) || s.min_lod<0 || s.max_lod<s.min_lod)throw AirError("Intel sampler LOD range");
        if(auto compare=spec->getString("compare")){
          static const std::pair<const char *,VkCompareOp> ops[]={{"never",VK_COMPARE_OP_NEVER},{"less",VK_COMPARE_OP_LESS},{"equal",VK_COMPARE_OP_EQUAL},
            {"lessequal",VK_COMPARE_OP_LESS_OR_EQUAL},{"greater",VK_COMPARE_OP_GREATER},{"notequal",VK_COMPARE_OP_NOT_EQUAL},
            {"greaterequal",VK_COMPARE_OP_GREATER_OR_EQUAL},{"always",VK_COMPARE_OP_ALWAYS}};
          for(auto &[name,op]:ops)if(*compare==name)compareOp=op;
          if(compareOp==VK_COMPARE_OP_MAX_ENUM)throw AirError("Intel explicit sampler compare function");
        }
      }
      if(s.anisotropy>1 || (s.compare!=0 && s.compare!=8))throw AirError("Intel sampler mode unsupported");
      // Pixel coordinates map to Vulkan unnormalized coordinates, which allow no mips and only clamping.
      if(s.pixel_coords && (s.mip_filter || s.address[0]>1 || s.address[1]>1))throw AirError("Intel pixel-coordinate sampler mode unsupported");
      // Mirror-clamp requires a separately enabled device feature.
      for(auto a:s.address)if(a>=4)throw AirError("Intel sampler address mode unsupported");
      static const VkSamplerAddressMode modes[]={VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER,VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,VK_SAMPLER_ADDRESS_MODE_REPEAT,VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT};
      VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};si.magFilter=s.mag_linear?VK_FILTER_LINEAR:VK_FILTER_NEAREST;si.minFilter=s.min_linear?VK_FILTER_LINEAR:VK_FILTER_NEAREST;
      si.mipmapMode=s.mip_filter==2?VK_SAMPLER_MIPMAP_MODE_LINEAR:VK_SAMPLER_MIPMAP_MODE_NEAREST;si.addressModeU=modes[s.address[0]];si.addressModeV=modes[s.address[1]];si.addressModeW=modes[s.address[2]];
      si.minLod=s.mip_filter?s.min_lod:0;si.maxLod=s.mip_filter?(std::isfinite(s.max_lod)?s.max_lod:VK_LOD_CLAMP_NONE):0;si.borderColor=s.border==2?VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE:s.border==1?VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK:VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
      si.unnormalizedCoordinates=s.pixel_coords;
      if(compareOp!=VK_COMPARE_OP_MAX_ENUM){si.compareEnable=VK_TRUE;si.compareOp=compareOp;}
      VkSampler sampler;check(vkCreateSampler(d.device,&si,nullptr,&sampler),"sampler");samplers[slot]=sampler;
    }
    if(images.empty() && samplers.empty())return;
    if(plugin)return;
    std::vector<VkDescriptorSetLayoutBinding> bindings;
    for(auto &[slot,image]:images)bindings.push_back({slot,VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,1,stages,nullptr});
    for(auto [slot,sampler]:samplers)bindings.push_back({16+slot,VK_DESCRIPTOR_TYPE_SAMPLER,1,stages,nullptr});
    VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};li.bindingCount=bindings.size();li.pBindings=bindings.data();
    check(vkCreateDescriptorSetLayout(d.device,&li,nullptr,&layout),"texture layout");
    std::vector<VkDescriptorPoolSize> sizes;
    if(!images.empty())sizes.push_back({VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,uint32_t(images.size())});
    if(!samplers.empty())sizes.push_back({VK_DESCRIPTOR_TYPE_SAMPLER,uint32_t(samplers.size())});
    VkDescriptorPoolCreateInfo pi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};pi.maxSets=1;pi.poolSizeCount=sizes.size();pi.pPoolSizes=sizes.data();
    check(vkCreateDescriptorPool(d.device,&pi,nullptr,&pool),"texture descriptor pool");
    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};ai.descriptorPool=pool;ai.descriptorSetCount=1;ai.pSetLayouts=&layout;
    check(vkAllocateDescriptorSets(d.device,&ai,&set),"texture descriptor set");
    VkDescriptorImageInfo ii{};VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};write.dstSet=set;write.descriptorCount=1;write.pImageInfo=&ii;
    for(auto &[slot,image]:images){ii={VK_NULL_HANDLE,image.view,VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};write.dstBinding=slot;write.descriptorType=VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;vkUpdateDescriptorSets(d.device,1,&write,0,nullptr);}
    for(auto [slot,sampler]:samplers){ii={sampler,VK_NULL_HANDLE,VK_IMAGE_LAYOUT_UNDEFINED};write.dstBinding=16+slot;write.descriptorType=VK_DESCRIPTOR_TYPE_SAMPLER;vkUpdateDescriptorSets(d.device,1,&write,0,nullptr);}
    auto *n=fs.nir;std::map<unsigned,nir_variable *> textureVars;
    for(auto &[slot,image]:images){auto *v=nir_variable_create(n,nir_var_uniform,glsl_texture_type(image.dim,image.array,image.baseType),"image");v->data.descriptor_set=descriptorSet;v->data.binding=slot;textureVars[slot]=v;}
    std::map<unsigned,nir_variable *> samplerVars;
    for(auto [slot,sampler]:samplers){auto *v=nir_variable_create(n,nir_var_uniform,glsl_bare_sampler_type(),"sampler");v->data.descriptor_set=descriptorSet;v->data.binding=16+slot;samplerVars[slot]=v;}
    nir_foreach_function_impl(impl,n){nir_builder b=nir_builder_create(impl);
      nir_foreach_block(block,impl)nir_foreach_instr_safe(instr,block){
        if(instr->type!=nir_instr_type_tex)continue;auto *tex=nir_instr_as_tex(instr);
        if(!images.count(tex->texture_index) || tex->sampler_dim!=images.at(tex->texture_index).dim || tex->is_array!=images.at(tex->texture_index).array || (tex->is_shadow && images.at(tex->texture_index).aspect!=VK_IMAGE_ASPECT_DEPTH_BIT))
          throw AirError("Intel texture instruction contract");
        b.cursor=nir_before_instr(instr);
        nir_tex_instr_add_src(tex,nir_tex_src_texture_deref,&nir_build_deref_var(&b,textureVars.at(tex->texture_index))->def);
        if(nir_tex_instr_need_sampler(tex)) {
          if(!samplerVars.count(tex->sampler_index))throw AirError("missing Intel sampler");
          nir_tex_instr_add_src(tex,nir_tex_src_sampler_deref,&nir_build_deref_var(&b,samplerVars.at(tex->sampler_index))->def);
        }
        tex->texture_index=tex->sampler_index=0;
      }
    }
  }
  void transfer(VkCommandBuffer command) {
    for(auto &[slot,resource]:images){
    auto image=resource.image;auto upload=resource.upload;
    VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};barrier.oldLayout=VK_IMAGE_LAYOUT_UNDEFINED;barrier.newLayout=VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.srcQueueFamilyIndex=barrier.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;barrier.image=image;barrier.subresourceRange={resource.aspect,0,unsigned(resource.copies.size()),0,resource.layers};barrier.dstAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(command,VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,0,0,nullptr,0,nullptr,1,&barrier);
    vkCmdCopyBufferToImage(command,upload.buffer,image,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,resource.copies.size(),resource.copies.data());
    barrier.oldLayout=VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;barrier.newLayout=VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    barrier.srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;barrier.dstAccessMask=VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(command,VK_PIPELINE_STAGE_TRANSFER_BIT,pipelineStage,0,0,nullptr,0,nullptr,1,&barrier);
  }
    }
  ~GraphicsTextures(){if(pool)vkDestroyDescriptorPool(d.device,pool,nullptr);if(layout)vkDestroyDescriptorSetLayout(d.device,layout,nullptr);
    for(auto [slot,sampler]:samplers)vkDestroySampler(d.device,sampler,nullptr);
    for(auto &[slot,r]:images){if(r.view)vkDestroyImageView(d.device,r.view,nullptr);if(r.image)vkDestroyImage(d.device,r.image,nullptr);if(r.memory)vkFreeMemory(d.device,r.memory,nullptr);}}
};
