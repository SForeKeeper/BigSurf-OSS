// Same-build ANV graphics ingress. Included after the shared Vulkan/NIR helpers.
#include "intel_textures.hpp"
#include "blend_state.hpp"
#include "blend_profile.hpp"
#include "raster_state.hpp"
#include "interpolation_profile.hpp"
#include "intel_fetch.hpp"
#include "intel_quad.hpp"
// Vertex counts are bounded only by the captured buffers (checked below); Core
// Animation's blur-radius scene draws 150 vertices in one call.
static Bytes graphics(Device &d, const std::string &root, const json::Object &test) {
  const bool container=containerIngress();
  if(text(test,"cull")!="none" ||
     text(test,"topology")!="triangle" || (number(test,"vertex_count")==0 || number(test,"vertex_count")%3 || number(test,"vertex_count")>3*65536))
    throw AirError("Intel graphics draw state unsupported");
  unsigned w=number(test,"width"),h=number(test,"height");
  auto region=rasterState(test,w,h);
  auto *aux=test.getObject("auxiliary_target");
  if(aux && (number(*aux,"index")!=1 || text(*aux,"format")!="rgba16float"))throw AirError("Intel auxiliary target requires RGBA16Float attachment one");
  auto *scalar=test.getObject("scalar_target");
  if(scalar && (!aux || number(*scalar,"index")!=2 || text(*scalar,"format")!="r32float"))throw AirError("scalar target requires attachment two R32Float and attachment one");
  unsigned scalarMask=scalar?unsigned(scalar->getInteger("write_mask").value_or(1)):0;
  if(scalarMask>1)throw AirError("scalar target write mask");
  unsigned auxMask=aux?unsigned(aux->getInteger("write_mask").value_or(15)):15;
  if(auxMask>15)throw AirError("auxiliary write mask range");
  if(!w || !h || (text(test,"format")!="rgba8unorm" && text(test,"format")!="bgra8unorm" && text(test,"format")!="rgba16float") || number(test,"samples")!=1)
    throw AirError("Intel graphics requires single-sample RGBA8/BGRA8/RGBA16Float");
  bool primaryHalf=text(test,"format")=="rgba16float";unsigned primaryBpp=primaryHalf?8:4;
  std::array<std::map<unsigned,Buffer>,2> buffers;
  std::array<std::array<uint64_t,32>,2> addresses={};
  const char *bufferKeys[]={"vertex_buffers","fragment_buffers"};
  for(unsigned stage=0;stage<2;stage++) {
    auto *list=test.getArray(bufferKeys[stage]);if(!list)list=test.getArray("buffers");
    if(!list)throw AirError("missing graphics buffers");
    for(auto &value:*list) {
      auto &spec=*value.getAsObject();unsigned slot=number(spec,"slot");
      if(slot>=31 || number(spec,"offset"))throw AirError("Intel graphics buffer slot/offset");
      buffers[stage][slot]=d.allocate(read(root+"/"+text(spec,"input")));
      addresses[stage][slot]=buffers[stage][slot].address;
    }
  }
  static const nir_shader_compiler_options options={};
  std::array<AirFrontendResult,2> shaders;
  std::array<VkPipelineShaderStageNirCreateInfoMESA,2> nirInfo={};
  std::array<VkPipelineShaderStageCreateInfo,2> stages={};
  const char *keys[]={"vertex","fragment"};
  for(unsigned i=0;i<2;i++) {
    AirOptions air;air.pluginAddressTable=true;air.gridSizeIntrinsic=container;air.entry=text(test,keys[i]);air.expectStage=i?MESA_SHADER_FRAGMENT:MESA_SHADER_VERTEX;air.coherentFramebufferFetch=i && d.pixelInterlock;
    auto *constants=test.getObject((std::string(keys[i])+"_constants").c_str());if(!constants)constants=test.getObject("constants");
    if(constants)for(auto &kv:*constants){std::vector<double> values;
      if(auto *array=kv.second.getAsArray()){for(auto &v:*array){auto n=v.getAsNumber();if(!n)throw AirError("constant component");values.push_back(*n);}}
      else {auto n=kv.second.getAsNumber();if(!n)throw AirError("constant value");values.push_back(*n);}
      if(values.empty())throw AirError("empty constant");air.fc[std::stoi(kv.first.str())]=std::move(values);
    }
    shaders[i]=air_frontend((root+"/"+text(test,(std::string(keys[i])+"_air").c_str())).c_str(),air,&options);
    if(i==1)lowerCasePixelSamplers(shaders[i],test);
    for(const auto &b:shaders[i].bindings)if(b.used) {
      if(i==1 && b.kind=="fb_fetch")continue;
      // Sampled bindings are validated together by GraphicsTextures::setup.
      if(i==1 && (b.kind=="texture" || b.kind=="sampler" || b.kind=="constexpr_sampler"))continue;
      if(b.kind!="ubo" && b.kind!="device_buffer")throw AirError("Intel graphics binding unsupported: "+b.kind);
      if(b.metal_index<0 || !buffers[i].count(b.metal_index))throw AirError("missing Intel graphics buffer");
    }
    auto *n=shaders[i].nir;
    nir_foreach_variable_with_modes(v,n,nir_var_shader_in|nir_var_shader_out)
      if(glsl_get_base_type(v->type)==GLSL_TYPE_FLOAT16 && !d.halfIO)throw AirError("Intel half graphics IO unavailable");
    if(n->constant_data_size)addresses[i][31]=d.allocate(Bytes((uint8_t *)n->constant_data,(uint8_t *)n->constant_data+n->constant_data_size)).address;
    nirInfo[i].sType=VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_NIR_CREATE_INFO_MESA;nirInfo[i].nir=n;
    stages[i].sType=VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;stages[i].pNext=&nirInfo[i];
    stages[i].stage=i?VK_SHADER_STAGE_FRAGMENT_BIT:VK_SHADER_STAGE_VERTEX_BIT;
    stages[i].pName=nir_shader_get_entrypoint(n)->function->name;
  }
  std::map<std::string,AirVarying> varyings;
  for(const auto &v:shaders[0].varyings)varyings[v.name]=v;
  for(const auto &v:shaders[1].varyings) {
    auto it=varyings.find(v.name);
    if(it==varyings.end() || it->second.comps!=v.comps || it->second.bits!=v.bits || it->second.base!=v.base)
      throw AirError("Intel graphics varying mismatch: "+v.name);
  }
  nir_foreach_shader_in_variable(v,shaders[1].nir)if(v->data.location>=VARYING_SLOT_VAR0)
    v->data.location=VARYING_SLOT_VAR0+varyings.at(v->name).slot;
  lowerInterpolationProfile(shaders[0],shaders[1],test,region,false);
  bool sourceFramebufferFetch=shaders[1].uses_fb_fetch;
  bool shaderBlend=lowerBlendProfile(shaders[1],test);
  GraphicsQuadCapture quad(d);quad.lower(shaders[1],test,w,h,sourceFramebufferFetch);
  GraphicsFetch fetch(d);fetch.dset=container?2:1;fetch.lower(shaders[1],test,shaderBlend);
  // Storage images use RGBA; convert BGRA bytes only at the upload/readback boundary.
  bool fetchBgra=fetch.active && test.getString("format")=="bgra8unorm";
  GraphicsTextures textures(d);textures.plugin=container;textures.setup(root,test,shaders[1]);
  std::array<StageContainer,2> containers;PluginSet vertexSet(d),fragmentSet(d);
  // The quad capture profile's capture pass is harness evaluation: it draws with the test ABI (its own fragment
  // shader and a test-ABI copy of the vertex shader), while the scene's pipeline goes through containers.
  nir_shader *captureVertex=nullptr;VkPipelineShaderStageNirCreateInfoMESA captureVertexInfo{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_NIR_CREATE_INFO_MESA};
  if(container && test.getString("quad_profile")) {
    captureVertex=nir_shader_clone(nullptr,shaders[0].nir);adapt(captureVertex,shaders[0],0);captureVertexInfo.nir=captureVertex;
  }
  if(container) {
    // Render stages are compiled with safe alignment (BSN_OPT_SAFE_ALIGN).
    for(unsigned i=0;i<2;i++)containers[i].adapt(shaders[i],BSN_OPT_SAFE_ALIGN);
    containers[1].link(containers[0]);
    std::map<unsigned,VkImageView> views;for(auto &[slot,image]:textures.images)views[slot]=image.view;
    vertexSet.build(containers[0].side,VK_SHADER_STAGE_VERTEX_BIT,buffers[0],{},{});
    fragmentSet.build(containers[1].side,VK_SHADER_STAGE_FRAGMENT_BIT,buffers[1],views,textures.samplers);
    for(unsigned i=0;i<2;i++)containers[i].stage(stages[i]);
  } else for(unsigned i=0;i<2;i++)adapt(shaders[i].nir,shaders[i],i*8);

  VkImageCreateInfo imageInfo{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};imageInfo.imageType=VK_IMAGE_TYPE_2D;
  imageInfo.format=primaryHalf?VK_FORMAT_R16G16B16A16_SFLOAT:!fetch.active && test.getString("format")=="bgra8unorm"?VK_FORMAT_B8G8R8A8_UNORM:VK_FORMAT_R8G8B8A8_UNORM;imageInfo.extent={w,h,1};imageInfo.mipLevels=imageInfo.arrayLayers=1;
  imageInfo.samples=VK_SAMPLE_COUNT_1_BIT;imageInfo.tiling=VK_IMAGE_TILING_OPTIMAL;
  imageInfo.usage=VK_IMAGE_USAGE_TRANSFER_SRC_BIT|VK_IMAGE_USAGE_TRANSFER_DST_BIT|(fetch.active?(VK_IMAGE_USAGE_STORAGE_BIT|VK_IMAGE_USAGE_TRANSFER_DST_BIT):VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
  VkImage image;check(vkCreateImage(d.device,&imageInfo,nullptr,&image),"graphics image");
  VkMemoryRequirements req;vkGetImageMemoryRequirements(d.device,image,&req);
  VkPhysicalDeviceMemoryProperties memory;vkGetPhysicalDeviceMemoryProperties(d.physical,&memory);
  uint32_t type=UINT32_MAX;
  for(unsigned i=0;i<memory.memoryTypeCount;i++)if(req.memoryTypeBits&(1u<<i)){type=i;break;}
  if(type==UINT32_MAX)throw AirError("image memory type");
  VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};allocation.allocationSize=req.size;allocation.memoryTypeIndex=type;
  VkDeviceMemory imageMemory;check(vkAllocateMemory(d.device,&allocation,nullptr,&imageMemory),"image memory");
  check(vkBindImageMemory(d.device,image,imageMemory,0),"bind image");
  VkImageViewCreateInfo viewInfo{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};viewInfo.image=image;viewInfo.viewType=VK_IMAGE_VIEW_TYPE_2D;
  viewInfo.format=imageInfo.format;viewInfo.subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
  VkImageView view;check(vkCreateImageView(d.device,&viewInfo,nullptr,&view),"image view");
  VkImage auxImage{};VkDeviceMemory auxMemory{};VkImageView auxView{};
  if(aux){auto info=imageInfo;info.format=VK_FORMAT_R16G16B16A16_SFLOAT;
    check(vkCreateImage(d.device,&info,nullptr,&auxImage),"auxiliary image");
    VkMemoryRequirements requirements;vkGetImageMemoryRequirements(d.device,auxImage,&requirements);unsigned type=0;
    while(type<memory.memoryTypeCount && !(requirements.memoryTypeBits&(1u<<type)))type++;
    if(type==memory.memoryTypeCount)throw AirError("auxiliary memory type");
    VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};allocation.allocationSize=requirements.size;allocation.memoryTypeIndex=type;
    check(vkAllocateMemory(d.device,&allocation,nullptr,&auxMemory),"auxiliary memory");check(vkBindImageMemory(d.device,auxImage,auxMemory,0),"auxiliary bind");
    auto infoView=viewInfo;infoView.image=auxImage;infoView.format=info.format;check(vkCreateImageView(d.device,&infoView,nullptr,&auxView),"auxiliary view");
  }
  VkImage scalarImage{};VkDeviceMemory scalarMemory{};VkImageView scalarView{};
  if(scalar){auto info=imageInfo;info.format=VK_FORMAT_R32_SFLOAT;
    check(vkCreateImage(d.device,&info,nullptr,&scalarImage),"scalar image");
    VkMemoryRequirements requirements;vkGetImageMemoryRequirements(d.device,scalarImage,&requirements);unsigned type=0;
    while(type<memory.memoryTypeCount && !(requirements.memoryTypeBits&(1u<<type)))type++;
    if(type==memory.memoryTypeCount)throw AirError("scalar memory type");
    VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};allocation.allocationSize=requirements.size;allocation.memoryTypeIndex=type;
    check(vkAllocateMemory(d.device,&allocation,nullptr,&scalarMemory),"scalar memory");check(vkBindImageMemory(d.device,scalarImage,scalarMemory,0),"scalar bind");
    auto infoView=viewInfo;infoView.image=scalarImage;infoView.format=info.format;check(vkCreateImageView(d.device,&infoView,nullptr,&scalarView),"scalar view");
  }
  fetch.setup(view,auxView,scalarView);
  Buffer initial{};
  if(auto path=test.getString("initial_target")) {
    auto bytes=read(root+"/"+path->str());if(bytes.size()!=size_t(w)*h*primaryBpp)throw AirError("initial target extent");
    if(fetchBgra)for(size_t i=0;i<bytes.size();i+=4)std::swap(bytes[i],bytes[i+2]);
    initial=d.allocate(bytes);
  }
  Buffer auxInitial{};
  if(aux)if(auto path=aux->getString("input")){auto bytes=read(root+"/"+path->str());
    if(bytes.size()!=size_t(w)*h*8)throw AirError("auxiliary input extent");auxInitial=d.allocate(bytes);
  }
  Buffer scalarInitial{};
  if(scalar)if(auto path=scalar->getString("input")){auto bytes=read(root+"/"+path->str());
    if(bytes.size()!=size_t(w)*h*4)throw AirError("scalar input extent");scalarInitial=d.allocate(bytes);
  }
  VkAttachmentDescription attachment{};attachment.format=imageInfo.format;attachment.samples=VK_SAMPLE_COUNT_1_BIT;
  attachment.loadOp=initial.buffer?VK_ATTACHMENT_LOAD_OP_LOAD:VK_ATTACHMENT_LOAD_OP_CLEAR;attachment.storeOp=VK_ATTACHMENT_STORE_OP_STORE;
  attachment.stencilLoadOp=VK_ATTACHMENT_LOAD_OP_DONT_CARE;attachment.stencilStoreOp=VK_ATTACHMENT_STORE_OP_DONT_CARE;
  attachment.initialLayout=initial.buffer?VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:VK_IMAGE_LAYOUT_UNDEFINED;attachment.finalLayout=VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
  VkAttachmentDescription attachments[]={attachment,attachment,attachment};attachments[1].format=VK_FORMAT_R16G16B16A16_SFLOAT;
  attachments[1].loadOp=auxInitial.buffer?VK_ATTACHMENT_LOAD_OP_LOAD:VK_ATTACHMENT_LOAD_OP_CLEAR;attachments[1].initialLayout=auxInitial.buffer?VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:VK_IMAGE_LAYOUT_UNDEFINED;
  attachments[2].format=VK_FORMAT_R32_SFLOAT;attachments[2].loadOp=scalarInitial.buffer?VK_ATTACHMENT_LOAD_OP_LOAD:VK_ATTACHMENT_LOAD_OP_CLEAR;
  attachments[2].initialLayout=scalarInitial.buffer?VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:VK_IMAGE_LAYOUT_UNDEFINED;
  unsigned targetCount=fetch.active?0:scalar?3:aux?2:1;
  VkAttachmentReference colors[]={{0,VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL},{1,VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL},{2,VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL}};
  VkSubpassDescription subpass{};subpass.pipelineBindPoint=VK_PIPELINE_BIND_POINT_GRAPHICS;subpass.colorAttachmentCount=targetCount;subpass.pColorAttachments=colors;
  VkSubpassDependency dependency{};dependency.srcSubpass=0;dependency.dstSubpass=VK_SUBPASS_EXTERNAL;
  dependency.srcStageMask=VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;dependency.dstStageMask=VK_PIPELINE_STAGE_TRANSFER_BIT;
  dependency.srcAccessMask=VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;dependency.dstAccessMask=VK_ACCESS_TRANSFER_READ_BIT;
  VkRenderPassCreateInfo passInfo{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};passInfo.attachmentCount=targetCount;passInfo.pAttachments=attachments;
  passInfo.subpassCount=1;passInfo.pSubpasses=&subpass;passInfo.dependencyCount=fetch.active?0:1;passInfo.pDependencies=&dependency;
  VkRenderPass pass;check(vkCreateRenderPass(d.device,&passInfo,nullptr,&pass),"render pass");
  VkFramebufferCreateInfo frameInfo{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};frameInfo.renderPass=pass;frameInfo.attachmentCount=targetCount;
  VkImageView views[]={view,auxView,scalarView};frameInfo.pAttachments=views;frameInfo.width=w;frameInfo.height=h;frameInfo.layers=1;
  VkFramebuffer frame;check(vkCreateFramebuffer(d.device,&frameInfo,nullptr,&frame),"framebuffer");
  VkPushConstantRange push[]={{VK_SHADER_STAGE_VERTEX_BIT,0,8},{VK_SHADER_STAGE_FRAGMENT_BIT,8,8}};
  VkPipelineLayoutCreateInfo layoutInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};layoutInfo.pushConstantRangeCount=2;layoutInfo.pPushConstantRanges=push;
  if(textures.layout){layoutInfo.setLayoutCount=1;layoutInfo.pSetLayouts=&textures.layout;}
  VkDescriptorSetLayout sets[]={textures.layout?textures.layout:fetch.empty,fetch.layout};
  if(fetch.active){layoutInfo.setLayoutCount=2;layoutInfo.pSetLayouts=sets;}
  VkDescriptorSetLayout pluginSets[]={vertexSet.layout,fragmentSet.layout,fetch.layout};
  if(container){layoutInfo.pushConstantRangeCount=0;layoutInfo.setLayoutCount=fetch.active?3:2;layoutInfo.pSetLayouts=pluginSets;}
  VkPipelineLayout layout;check(vkCreatePipelineLayout(d.device,&layoutInfo,nullptr,&layout),"graphics layout");
  std::vector<VkVertexInputAttributeDescription> attrs;
  std::map<unsigned,VkVertexInputBindingDescription> bindingMap;
  for(const auto &a:shaders[0].attributes) {
    VkVertexInputAttributeDescription attr{};attr.location=a.index;unsigned stride=24;
    if(auto *layout=test.getArray("vertex_attributes")) {
      const json::Object *match=nullptr;for(auto &item:*layout)if(number(*item.getAsObject(),"index")==unsigned(a.index))match=item.getAsObject();
      if(!match)throw AirError("missing vertex attribute descriptor");
      static const std::map<std::string,VkFormat> formats={{"float2",VK_FORMAT_R32G32_SFLOAT},{"float4",VK_FORMAT_R32G32B32A32_SFLOAT},{"half4",VK_FORMAT_R16G16B16A16_SFLOAT},{"uchar4normalized",VK_FORMAT_R8G8B8A8_UNORM}};
      auto it=formats.find(text(*match,"format"));if(it==formats.end())throw AirError("unsupported vertex format");
      attr.format=it->second;attr.binding=number(*match,"buffer");attr.offset=number(*match,"offset");stride=number(*match,"stride");
    }else {
      if(test.getString("vertex_layout")!="skylight_color" || a.index>1)throw AirError("Intel graphics vertex layout unsupported");
      attr.format=a.index==0?VK_FORMAT_R32G32B32A32_SFLOAT:VK_FORMAT_R32G32_SFLOAT;attr.offset=a.index==0?0:16;
    }
    if(!buffers[0].count(attr.binding))throw AirError("missing vertex buffer");
    if(bindingMap.count(attr.binding) && bindingMap.at(attr.binding).stride!=stride)throw AirError("inconsistent vertex stride");
    bindingMap[attr.binding]={attr.binding,stride,VK_VERTEX_INPUT_RATE_VERTEX};attrs.push_back(attr);
  }
  std::vector<VkVertexInputBindingDescription> vertexBindings;for(auto &kv:bindingMap)vertexBindings.push_back(kv.second);
  VkPipelineVertexInputStateCreateInfo vertexInput{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
  vertexInput.vertexAttributeDescriptionCount=attrs.size();vertexInput.pVertexAttributeDescriptions=attrs.data();
  vertexInput.vertexBindingDescriptionCount=vertexBindings.size();vertexInput.pVertexBindingDescriptions=vertexBindings.data();
  Buffer index{};VkIndexType indexType=VK_INDEX_TYPE_UINT16;
  if(auto *spec=test.getObject("index_buffer")) {
    unsigned size=number(*spec,"size");if(size!=2 && size!=4)throw AirError("index size");
    auto bytes=read(root+"/"+text(*spec,"input"));if(bytes.size()<size_t(number(test,"vertex_count"))*size)throw AirError("index extent");
    index=d.allocate(bytes);indexType=size==2?VK_INDEX_TYPE_UINT16:VK_INDEX_TYPE_UINT32;
  }
  VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};assembly.topology=VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

  VkViewport viewport{region.x,region.y+region.height,region.width,-region.height,region.near,region.far};VkRect2D scissor{{int32_t(region.sx),int32_t(region.sy)},{region.sw,region.sh}};
  VkPipelineViewportStateCreateInfo viewportInfo{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};viewportInfo.viewportCount=viewportInfo.scissorCount=1;
  viewportInfo.pViewports=&viewport;viewportInfo.pScissors=&scissor;
  VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};raster.polygonMode=VK_POLYGON_MODE_FILL;raster.lineWidth=1;raster.frontFace=VK_FRONT_FACE_COUNTER_CLOCKWISE;
  VkPipelineMultisampleStateCreateInfo samples{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};samples.rasterizationSamples=VK_SAMPLE_COUNT_1_BIT;
  auto config=blendState(test);if(shaderBlend)config.enabled=false;
  static const VkBlendFactor factors[]={VK_BLEND_FACTOR_ZERO,VK_BLEND_FACTOR_ONE,VK_BLEND_FACTOR_SRC_COLOR,VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR,
    VK_BLEND_FACTOR_DST_COLOR,VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR,VK_BLEND_FACTOR_SRC_ALPHA,VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,VK_BLEND_FACTOR_DST_ALPHA,VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA};
  static const VkBlendOp ops[]={VK_BLEND_OP_ADD,VK_BLEND_OP_SUBTRACT,VK_BLEND_OP_REVERSE_SUBTRACT,VK_BLEND_OP_MIN,VK_BLEND_OP_MAX};
  VkPipelineColorBlendAttachmentState blend{};blend.colorWriteMask=0xf;blend.blendEnable=config.enabled;
  blend.srcColorBlendFactor=factors[config.srcRGB];blend.dstColorBlendFactor=factors[config.dstRGB];blend.colorBlendOp=ops[config.rgbOp];
  blend.srcAlphaBlendFactor=factors[config.srcAlpha];blend.dstAlphaBlendFactor=factors[config.dstAlpha];blend.alphaBlendOp=ops[config.alphaOp];
  if(aux && !fetch.active && (config.enabled || auxMask!=15 || scalar) && !d.independentBlend)throw AirError("independent attachment blending unavailable");
  VkPipelineColorBlendAttachmentState blends[]={blend,blend,blend};blends[1].blendEnable=VK_FALSE;blends[1].colorWriteMask=auxMask;blends[2].blendEnable=VK_FALSE;blends[2].colorWriteMask=scalarMask;
  VkPipelineColorBlendStateCreateInfo blendInfo{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};blendInfo.attachmentCount=targetCount;blendInfo.pAttachments=blends;
  VkGraphicsPipelineCreateInfo pipelineInfo{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};pipelineInfo.stageCount=2;pipelineInfo.pStages=stages.data();
  pipelineInfo.pVertexInputState=&vertexInput;pipelineInfo.pInputAssemblyState=&assembly;pipelineInfo.pViewportState=&viewportInfo;
  pipelineInfo.pRasterizationState=&raster;pipelineInfo.pMultisampleState=&samples;pipelineInfo.pColorBlendState=&blendInfo;
  pipelineInfo.layout=layout;pipelineInfo.renderPass=pass;
  std::array<uint64_t,2> tables;
  for(unsigned i=0;i<2;i++)tables[i]=d.allocate(Bytes((uint8_t *)addresses[i].data(),(uint8_t *)addresses[i].data()+sizeof(addresses[i]))).address;
  if(captureVertex) {
    VkPipelineLayoutCreateInfo captureLayoutInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};captureLayoutInfo.pushConstantRangeCount=2;captureLayoutInfo.pPushConstantRanges=push;
    VkPipelineLayout captureLayout;check(vkCreatePipelineLayout(d.device,&captureLayoutInfo,nullptr,&captureLayout),"quad capture layout");
    std::array<VkPipelineShaderStageCreateInfo,2> captureStages=stages;captureStages[0].pNext=&captureVertexInfo;
    captureStages[0].pName=nir_shader_get_entrypoint(captureVertex)->function->name;
    auto captureInfo=pipelineInfo;captureInfo.layout=captureLayout;captureInfo.pStages=captureStages.data();
    quad.run(captureInfo,tables,vertexBindings,buffers[0],index,indexType,number(test,"vertex_count"));
    vkDestroyPipelineLayout(d.device,captureLayout,nullptr);ralloc_free(captureVertex);
  } else quad.run(pipelineInfo,tables,vertexBindings,buffers[0],index,indexType,number(test,"vertex_count"));
  VkPipeline pipeline;check(vkCreateGraphicsPipelines(d.device,VK_NULL_HANDLE,1,&pipelineInfo,nullptr,&pipeline),"graphics pipeline");
  auto output=d.allocate(Bytes(size_t(w)*h*primaryBpp));Buffer auxOutput{};if(aux)auxOutput=d.allocate(Bytes(size_t(w)*h*8));Buffer scalarOutput{};if(scalar)scalarOutput=d.allocate(Bytes(size_t(w)*h*4));
  VkCommandPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};poolInfo.queueFamilyIndex=d.family;
  VkCommandPool pool;check(vkCreateCommandPool(d.device,&poolInfo,nullptr,&pool),"graphics command pool");
  VkCommandBufferAllocateInfo commandInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};commandInfo.commandPool=pool;commandInfo.level=VK_COMMAND_BUFFER_LEVEL_PRIMARY;commandInfo.commandBufferCount=1;
  VkCommandBuffer command;check(vkAllocateCommandBuffers(d.device,&commandInfo,&command),"graphics command buffer");
  VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};check(vkBeginCommandBuffer(command,&begin),"graphics begin");
  VkMemoryBarrier host{VK_STRUCTURE_TYPE_MEMORY_BARRIER};host.srcAccessMask=VK_ACCESS_HOST_WRITE_BIT;host.dstAccessMask=VK_ACCESS_SHADER_READ_BIT|VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT|VK_ACCESS_INDEX_READ_BIT|VK_ACCESS_TRANSFER_READ_BIT;
  vkCmdPipelineBarrier(command,VK_PIPELINE_STAGE_HOST_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT|VK_PIPELINE_STAGE_VERTEX_INPUT_BIT|VK_PIPELINE_STAGE_VERTEX_SHADER_BIT|VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,0,1,&host,0,nullptr,0,nullptr);
  textures.transfer(command);
  auto uploadTarget=[&](Buffer source,VkImage destination){if(!source.buffer)return;
    VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};barrier.image=destination;
    barrier.srcQueueFamilyIndex=barrier.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;
    barrier.subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};barrier.oldLayout=VK_IMAGE_LAYOUT_UNDEFINED;
    barrier.newLayout=VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;barrier.dstAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(command,VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,0,0,nullptr,0,nullptr,1,&barrier);
    VkBufferImageCopy upload{};upload.imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};upload.imageExtent={w,h,1};
    vkCmdCopyBufferToImage(command,source.buffer,destination,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,1,&upload);
    barrier.oldLayout=barrier.newLayout;barrier.newLayout=VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    barrier.srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;barrier.dstAccessMask=VK_ACCESS_COLOR_ATTACHMENT_READ_BIT|VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    vkCmdPipelineBarrier(command,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,0,0,nullptr,0,nullptr,1,&barrier);
  };
  if(!fetch.active){uploadTarget(initial,image);uploadTarget(auxInitial,auxImage);uploadTarget(scalarInitial,scalarImage);}
  VkClearValue clears[3]={};auto &clear=clears[0];if(auto *values=test.getArray("clear_color"))for(unsigned i=0;i<4;i++)clear.color.float32[i]=*(*values)[i].getAsNumber();
  fetch.initialize(command,image,clear,initial.buffer,w,h);
  if(aux)fetch.initialize(command,auxImage,clears[1],auxInitial.buffer,w,h);
  if(scalar)fetch.initialize(command,scalarImage,clears[2],scalarInitial.buffer,w,h);
  VkRenderPassBeginInfo passBegin{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};passBegin.renderPass=pass;passBegin.framebuffer=frame;passBegin.renderArea={{0,0},{w,h}};passBegin.clearValueCount=targetCount;passBegin.pClearValues=clears;
  vkCmdBeginRenderPass(command,&passBegin,VK_SUBPASS_CONTENTS_INLINE);vkCmdBindPipeline(command,VK_PIPELINE_BIND_POINT_GRAPHICS,pipeline);
  if(container) {
    VkDescriptorSet bound[]={vertexSet.set,fragmentSet.set};uint32_t offsets[2]={0,0};
    vkCmdBindDescriptorSets(command,VK_PIPELINE_BIND_POINT_GRAPHICS,layout,0,2,bound,unsigned(vertexSet.table)+unsigned(fragmentSet.table),offsets);
    if(fetch.set)vkCmdBindDescriptorSets(command,VK_PIPELINE_BIND_POINT_GRAPHICS,layout,2,1,&fetch.set,0,nullptr);
  } else {
  if(textures.set)vkCmdBindDescriptorSets(command,VK_PIPELINE_BIND_POINT_GRAPHICS,layout,0,1,&textures.set,0,nullptr);
  if(fetch.set)vkCmdBindDescriptorSets(command,VK_PIPELINE_BIND_POINT_GRAPHICS,layout,1,1,&fetch.set,0,nullptr);
  // Disjoint push ranges select independent stage address tables, including shared slot numbers.
  for(unsigned i=0;i<2;i++)vkCmdPushConstants(command,layout,stages[i].stage,i*8,8,&tables[i]);
  }
  for(auto &binding:vertexBindings){VkDeviceSize offset=0;vkCmdBindVertexBuffers(command,binding.binding,1,&buffers[0].at(binding.binding).buffer,&offset);}
  if(index.buffer)vkCmdBindIndexBuffer(command,index.buffer,0,indexType);
  unsigned draws=test.getInteger("draw_count").value_or(1);if(!draws || draws>16)throw AirError("draw_count must be 1..16");
  for(unsigned i=0;i<draws;i++) {
    if(index.buffer)vkCmdDrawIndexed(command,number(test,"vertex_count"),1,0,0,0);
    else vkCmdDraw(command,number(test,"vertex_count"),1,0,0);
  }
  vkCmdEndRenderPass(command);
  fetch.readback(command,image);
  if(aux)fetch.readback(command,auxImage);
  if(scalar)fetch.readback(command,scalarImage);
  VkBufferImageCopy copy{};copy.imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};copy.imageExtent={w,h,1};
  vkCmdCopyImageToBuffer(command,image,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,output.buffer,1,&copy);
  if(aux)vkCmdCopyImageToBuffer(command,auxImage,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,auxOutput.buffer,1,&copy);
  if(scalar)vkCmdCopyImageToBuffer(command,scalarImage,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,scalarOutput.buffer,1,&copy);
  VkMemoryBarrier readback{VK_STRUCTURE_TYPE_MEMORY_BARRIER};readback.srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;readback.dstAccessMask=VK_ACCESS_HOST_READ_BIT;
  vkCmdPipelineBarrier(command,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_HOST_BIT,0,1,&readback,0,nullptr,0,nullptr);
  check(vkEndCommandBuffer(command),"graphics end");
  VkFenceCreateInfo fenceInfo{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};VkFence fence;check(vkCreateFence(d.device,&fenceInfo,nullptr,&fence),"graphics fence");
  VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};submit.commandBufferCount=1;submit.pCommandBuffers=&command;
  check(vkQueueSubmit(d.queue,1,&submit,fence),"graphics submit");
  auto waited=vkWaitForFences(d.device,1,&fence,VK_TRUE,30000000000ull);
  if(waited!=VK_SUCCESS){fprintf(stderr,"graphics wait: %d\n",waited);std::_Exit(2);}
  Bytes pixels((uint8_t *)output.mapped,(uint8_t *)output.mapped+output.size);
  if(fetchBgra)for(size_t i=0;i<pixels.size();i+=4)std::swap(pixels[i],pixels[i+2]);
  if(aux)pixels.insert(pixels.end(),(uint8_t *)auxOutput.mapped,(uint8_t *)auxOutput.mapped+auxOutput.size);
  if(scalar)pixels.insert(pixels.end(),(uint8_t *)scalarOutput.mapped,(uint8_t *)scalarOutput.mapped+scalarOutput.size);
  vkDestroyFence(d.device,fence,nullptr);vkDestroyCommandPool(d.device,pool,nullptr);vkDestroyPipeline(d.device,pipeline,nullptr);
  vkDestroyPipelineLayout(d.device,layout,nullptr);vkDestroyFramebuffer(d.device,frame,nullptr);vkDestroyRenderPass(d.device,pass,nullptr);
  vkDestroyImageView(d.device,view,nullptr);vkDestroyImage(d.device,image,nullptr);vkFreeMemory(d.device,imageMemory,nullptr);
  if(aux){vkDestroyImageView(d.device,auxView,nullptr);vkDestroyImage(d.device,auxImage,nullptr);vkFreeMemory(d.device,auxMemory,nullptr);}
  if(scalar){vkDestroyImageView(d.device,scalarView,nullptr);vkDestroyImage(d.device,scalarImage,nullptr);vkFreeMemory(d.device,scalarMemory,nullptr);}
  for(auto &s:shaders)ralloc_free(s.nir);
  return pixels;
}
