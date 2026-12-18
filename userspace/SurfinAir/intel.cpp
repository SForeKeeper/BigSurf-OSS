// N3: same-build direct NIR ingress into a process-local ANV driver.
#include "frontend/air2nir.h"
#include "llvm/Support/JSON.h"
#include "llvm/Support/MemoryBuffer.h"
#include "nir_builder.h"
#include "vk_internal_exts.h"
#include <vulkan/vulkan.h>
#include <array>
#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <cmath>
#include <cstring>
#include <fstream>
#include <map>
#include <vector>

using namespace llvm;
using Bytes = std::vector<uint8_t>;
static void check(VkResult result, const char *operation) {
  if (result != VK_SUCCESS) throw AirError(std::string(operation) + ": VkResult " + std::to_string(result));
}
static std::string text(const json::Object &o, const char *key) {
  auto value = o.getString(key); if (!value) throw AirError(std::string("missing ") + key);
  return value->str();
}
static unsigned number(const json::Object &o, const char *key) {
  auto value = o.getInteger(key); if (!value || *value < 0) throw AirError(std::string("invalid ") + key);
  return *value;
}
#include "implicit_tile.hpp"
static Bytes read(const std::string &path) {
  auto data = MemoryBuffer::getFile(path); if (!data) throw AirError("cannot read " + path);
  return Bytes((*data)->getBufferStart(), (*data)->getBufferEnd());
}
#include "linked_case.hpp"
struct Buffer { VkBuffer buffer{}; VkDeviceMemory memory{}; void *mapped{}; size_t size{}; VkDeviceAddress address{}; };
struct Device {
  VkInstance instance{}; VkPhysicalDevice physical{}; VkDevice device{}; VkQueue queue{};
  bool pixelInterlock=false, halfIO=false, independentBlend=false, fragmentStores=false, geometryShader=false, vertexStores=false;
  uint32_t family{}, timestampBits{}; VkPhysicalDeviceProperties properties{};
  VkPhysicalDeviceSubgroupSizeControlProperties subgroups{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_PROPERTIES};
  std::vector<Buffer> owned;
  Device() {
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO}; app.pApplicationName="BigSurf N3"; app.apiVersion=VK_API_VERSION_1_3;
    VkInstanceCreateInfo ci{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO}; ci.pApplicationInfo=&app;
    check(vkCreateInstance(&ci,nullptr,&instance),"instance");
    uint32_t count=0; check(vkEnumeratePhysicalDevices(instance,&count,nullptr),"enumerate devices");
    std::vector<VkPhysicalDevice> devices(count); check(vkEnumeratePhysicalDevices(instance,&count,devices.data()),"enumerate devices");
    for(auto candidate:devices) {
      VkPhysicalDeviceProperties p;vkGetPhysicalDeviceProperties(candidate,&p);
      if(p.vendorID==0x8086 && p.deviceID==0xa780) {physical=candidate;properties=p;break;}
    }
    if(!physical)throw AirError("required Intel UHD 770 (8086:a780) not enumerated");
    VkPhysicalDeviceDriverProperties driver{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};driver.pNext=&subgroups;
    VkPhysicalDeviceProperties2 properties2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};properties2.pNext=&driver;
    vkGetPhysicalDeviceProperties2(physical,&properties2);
    if(driver.driverID!=VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA)throw AirError("expected Mesa ANV driver");
    printf("device=%s vendor=%04x device_id=%04x driver=%s info=%s\n",properties.deviceName,properties.vendorID,properties.deviceID,driver.driverName,driver.driverInfo);
    if(properties.limits.maxPushConstantsSize<72)throw AirError("push constant limit");
    VkPhysicalDeviceBufferDeviceAddressFeatures address{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES};
    VkPhysicalDeviceFragmentShaderInterlockFeaturesEXT interlock{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_INTERLOCK_FEATURES_EXT};
    VkPhysicalDevice16BitStorageFeatures storage16{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES};
    VkPhysicalDeviceShaderFloat16Int8Features float16{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES};
    address.pNext=&storage16;storage16.pNext=&float16;float16.pNext=&interlock;
    VkPhysicalDeviceFeatures2 features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};features.pNext=&address;
    vkGetPhysicalDeviceFeatures2(physical,&features);
    if(!address.bufferDeviceAddress)throw AirError("buffer device address unavailable");
    address.bufferDeviceAddressCaptureReplay=address.bufferDeviceAddressMultiDevice=VK_FALSE;
    fragmentStores=features.features.fragmentStoresAndAtomics;geometryShader=features.features.geometryShader;vertexStores=features.features.vertexPipelineStoresAndAtomics;
    pixelInterlock=interlock.fragmentShaderPixelInterlock && fragmentStores;
    interlock.fragmentShaderSampleInterlock=interlock.fragmentShaderShadingRateInterlock=VK_FALSE;
    halfIO=storage16.storageInputOutput16;
    storage16.storageBuffer16BitAccess=storage16.uniformAndStorageBuffer16BitAccess=storage16.storagePushConstant16=VK_FALSE;
    float16.shaderInt8=VK_FALSE;
    if(!pixelInterlock)float16.pNext=nullptr;
    uint32_t families=0;vkGetPhysicalDeviceQueueFamilyProperties(physical,&families,nullptr);
    std::vector<VkQueueFamilyProperties> queues(families);vkGetPhysicalDeviceQueueFamilyProperties(physical,&families,queues.data());
    bool found=false;for(uint32_t i=0;i<families;i++)if((queues[i].queueFlags&(VK_QUEUE_COMPUTE_BIT|VK_QUEUE_GRAPHICS_BIT))==(VK_QUEUE_COMPUTE_BIT|VK_QUEUE_GRAPHICS_BIT)){family=i;found=true;break;}
    if(!found)throw AirError("no compute queue");
    timestampBits=queues[family].timestampValidBits;
    float priority=1;VkDeviceQueueCreateInfo qc{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};qc.queueFamilyIndex=family;qc.queueCount=1;qc.pQueuePriorities=&priority;
    VkDeviceCreateInfo dc{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};dc.pNext=&address;dc.queueCreateInfoCount=1;dc.pQueueCreateInfos=&qc;
    VkPhysicalDeviceFeatures enabled{};enabled.fragmentStoresAndAtomics=fragmentStores;enabled.geometryShader=geometryShader;enabled.vertexPipelineStoresAndAtomics=vertexStores;independentBlend=features.features.independentBlend;enabled.independentBlend=independentBlend;dc.pEnabledFeatures=&enabled;
    const char *extension=VK_EXT_FRAGMENT_SHADER_INTERLOCK_EXTENSION_NAME;
    if(pixelInterlock){dc.enabledExtensionCount=1;dc.ppEnabledExtensionNames=&extension;}
    check(vkCreateDevice(physical,&dc,nullptr,&device),"device");vkGetDeviceQueue(device,family,0,&queue);
  }
  Buffer allocate(const Bytes &bytes) {
    if(bytes.empty())throw AirError("empty test buffer");
    Buffer b;b.size=bytes.size();VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};info.size=b.size;
    info.usage=VK_BUFFER_USAGE_STORAGE_BUFFER_BIT|VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT|VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT|VK_BUFFER_USAGE_VERTEX_BUFFER_BIT|VK_BUFFER_USAGE_INDEX_BUFFER_BIT|VK_BUFFER_USAGE_TRANSFER_DST_BIT|VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    check(vkCreateBuffer(device,&info,nullptr,&b.buffer),"buffer");
    VkMemoryRequirements req;vkGetBufferMemoryRequirements(device,b.buffer,&req);
    VkPhysicalDeviceMemoryProperties mp;vkGetPhysicalDeviceMemoryProperties(physical,&mp);
    uint32_t type=UINT32_MAX;
    for(uint32_t i=0;i<mp.memoryTypeCount;i++)if((req.memoryTypeBits&(1u<<i)) &&
       (mp.memoryTypes[i].propertyFlags&(VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))==
       (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)){type=i;break;}
    if(type==UINT32_MAX)throw AirError("host coherent buffer memory unavailable");
    VkMemoryAllocateFlagsInfo flags{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO};flags.flags=VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
    VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};allocation.pNext=&flags;allocation.allocationSize=req.size;allocation.memoryTypeIndex=type;
    check(vkAllocateMemory(device,&allocation,nullptr,&b.memory),"memory");check(vkBindBufferMemory(device,b.buffer,b.memory,0),"bind memory");
    check(vkMapMemory(device,b.memory,0,b.size,0,&b.mapped),"map");memcpy(b.mapped,bytes.data(),b.size);
    VkBufferDeviceAddressInfo ai{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};ai.buffer=b.buffer;b.address=vkGetBufferDeviceAddress(device,&ai);
    if(!b.address)throw AirError("zero device address");owned.push_back(b);return b;
  }
  ~Device(){if(device){for(auto &b:owned){vkUnmapMemory(device,b.memory);vkDestroyBuffer(device,b.buffer,nullptr);vkFreeMemory(device,b.memory,nullptr);}vkDestroyDevice(device,nullptr);}if(instance)vkDestroyInstance(instance,nullptr);}
};

// Compute pushes eight buffer addresses plus constant data (72 bytes). Graphics
// uses stage-local GPU tables of 31 buffer addresses plus constant data, reached
// through two eight-byte push pointers. Entries are device addresses.
static void adapt(nir_shader *n, const AirFrontendResult &reflection, int tableOffset=-1) {
  nir_foreach_function_impl(impl,n) {
    nir_builder b=nir_builder_create(impl);
    nir_foreach_block(block,impl) nir_foreach_instr_safe(instr,block) {
      if(instr->type!=nir_instr_type_intrinsic)continue;
      auto *in=nir_instr_as_intrinsic(instr);b.cursor=nir_before_instr(instr);
      nir_def *replacement=nullptr;
      _nir_load_push_constant_indices pc={};pc.range=tableOffset<0?72:16;
      auto loadTable=[&](unsigned components,unsigned bits,nir_def *offset) {
        if(tableOffset<0)return _nir_build_load_push_constant(&b,components,bits,offset,pc);
        auto *table=_nir_build_load_push_constant(&b,1,64,nir_imm_int(&b,tableOffset),pc);
        _nir_load_global_indices load={};load.align_mul=8;
        return _nir_build_load_global(&b,components,bits,nir_iadd(&b,table,nir_u2u64(&b,offset)),load);
      };
      if(in->intrinsic==nir_intrinsic_load_ubo) {
        if(!nir_src_is_const(in->src[0]))throw AirError("dynamic UBO index unsupported");
        unsigned slot=nir_src_as_uint(in->src[0]);
        if(slot==unsigned(reflection.driver_table_ubo)) {
          replacement=loadTable(in->def.num_components,in->def.bit_size,in->src[1].ssa);
        } else {
          if(slot>=unsigned(tableOffset<0?8:31))throw AirError("N3 constant buffer slot exceeds address table");
          nir_def *base=loadTable(1,64,nir_imm_int(&b,slot*8));
          _nir_load_global_indices load={};load.align_mul=nir_intrinsic_align_mul(in);load.align_offset=nir_intrinsic_align_offset(in);
          replacement=_nir_build_load_global(&b,in->def.num_components,in->def.bit_size,
                      nir_iadd(&b,base,nir_u2u64(&b,in->src[1].ssa)),load);
        }
      } else if(in->intrinsic==nir_intrinsic_load_constant) {
        nir_def *base=loadTable(1,64,nir_imm_int(&b,tableOffset<0?64:248));
        nir_def *offset=nir_iadd_imm(&b,in->src[0].ssa,nir_intrinsic_base(in));
        _nir_load_global_indices load={};load.align_mul=nir_intrinsic_align_mul(in);load.align_offset=nir_intrinsic_align_offset(in);
        replacement=_nir_build_load_global(&b,in->def.num_components,in->def.bit_size,nir_iadd(&b,base,nir_u2u64(&b,offset)),load);
      }
      if(replacement)nir_def_replace(&in->def,replacement);
    }
  }
  n->info.num_ubos=0;n->num_uniforms=tableOffset<0?72:16;
  nir_shader_gather_info(n,nir_shader_get_entrypoint(n));
  nir_validate_shader(n,"BigSurf N3 resource adapter");
  // The internal same-build interface installs ANV's compiler options on its clone.
  n->options=nullptr;
}

#include "intel_container.hpp"
#include "intel_graphics.hpp"
#include "intel_storage.hpp"
#include <algorithm>
#include "kernel_lowering.hpp"
#include "intel_kernel.hpp"

int main(int argc,char **argv) {
  try {
    bool timing=std::getenv("BIGSURF_COMPUTE_TIMING")!=nullptr;
    auto now=[](){return std::chrono::steady_clock::now();};
    auto ns=[](auto begin,auto end){return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(end-begin).count());};
    if(argc!=4 && argc!=5)throw AirError("usage: intel CORPUS CASE_JSON OUTPUT [BASELINE_SPIRV]");
    std::string root=argv[1];auto data=MemoryBuffer::getFile(argv[2]);if(!data)throw AirError("case file");
    auto parsed=json::parse((*data)->getBuffer());if(!parsed)throw AirError(toString(parsed.takeError()));
    auto *test=parsed->getAsObject();if(!test)throw AirError("case object required");
    if(text(*test,"kind")=="render") {
      if(timing)throw AirError("compute timing does not support graphics cases");
      if(argc!=4)throw AirError("graphics SPIR-V baseline not implemented");
      Device d;glsl_type_singleton_init_or_ref();
      auto pixels=graphics(d,root,*test);
      std::ofstream file(argv[3],std::ios::binary);file.write((const char *)pixels.data(),pixels.size());
      if(!file)throw AirError("graphics output write");
      printf("completed %s route=%s bytes=%zu\n",text(*test,"id").c_str(),containerIngress()?"container":"direct-NIR",pixels.size());
      glsl_type_singleton_decref();return 0;
    }
    if(text(*test,"kind")!="compute")throw AirError("unknown case kind");
    ImplicitTile tile(*test);
    unsigned threads=number(*test,"threads"),group=number(*test,"group");
    if(!group || threads%group)throw AirError("N3 dispatch requires complete groups");
    const bool container=containerIngress() && argc==4;   // the SPIR-V baseline keeps its module
    Device d;ComputeStorageImage storage(d);KernelImages kernel(d);StageContainer kernelContainer;PluginSet kernelSet(d),noSet(d);GraphicsTextures kernelTextures(d);std::map<unsigned,Buffer> buffers;Buffer kernelTable{};std::array<uint64_t,9> addresses={};
    // A case binding a buffer above slot 7 (cnnNeuron's constant buffer(30), #105 N4) takes the 31-entry table too.
    bool wideTable=false;for(auto &value:*test->getArray("buffers"))if(auto *o=value.getAsObject())wideTable|=o->getInteger("slot").value_or(0)>=8;
    for(auto &value:*test->getArray("buffers")){
      // Kernel cases use the 31-entry address table (Core Animation binds buffer 9).
      auto &spec=*value.getAsObject();unsigned slot=number(spec,"slot");
      if(slot>=((test->getArray("storage_images") || test->getObject("implicit_tile") || wideTable)?31u:8u))throw AirError("N3 buffer slot exceeds address table");
      buffers[slot]=d.allocate(read(root+"/"+text(spec,"input")));if(slot<8)addresses[slot]=buffers[slot].address;
    }
    glsl_type_singleton_init_or_ref();AirFrontendResult shader;VkShaderModule module{};
    auto frontendStart=now();
    VkPipelineShaderStageNirCreateInfoMESA nir_info{};nir_info.sType=VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_NIR_CREATE_INFO_MESA;
    VkPipelineShaderStageCreateInfo stage{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};stage.stage=VK_SHADER_STAGE_COMPUTE_BIT;
    if(argc==5){
      Bytes spv=read(argv[4]);VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};mi.codeSize=spv.size();mi.pCode=(const uint32_t *)spv.data();
      check(vkCreateShaderModule(d.device,&mi,nullptr,&module),"baseline shader module");stage.module=module;stage.pName="main";
    }else{
      static const nir_shader_compiler_options options={};AirOptions air;air.gridSizeIntrinsic=container;air.entry=text(*test,"entry");air.expectStage=MESA_SHADER_COMPUTE;
      air.pluginAddressTable=true;   // the plugin's buffer contract (bsn_compile): constant buffers up to buffer(30)
      std::vector<const json::Object *> images;
      if(auto *image=test->getObject("storage_image"))images.push_back(image);
      if(auto *list=test->getArray("storage_images"))for(auto &value:*list)images.push_back(value.getAsObject());
      for(auto *image:images) {
        unsigned slot=number(*image,"slot");if(slot>=16)throw AirError("storage image format slot");
        auto format=image->getString("format");
        air.storageFormat[slot]=format=="rgba16float"?AIR_STORAGE_FLOAT16:format=="rgba32float"?AIR_STORAGE_FLOAT32:
            (format=="rgba8unorm" || format=="bgra8unorm")?AIR_STORAGE_UNORM8:AIR_STORAGE_UNKNOWN;
      }
      if(auto *block=test->getObject("imageblock")) {
        air.imageblockWidth=number(*block,"width");air.imageblockHeight=number(*block,"height");
      }
      tile.configure(air);
      caseLinkedFunctions(root + "/", *test, air);
      if(auto *constants=test->getObject("constants"))for(auto &kv:*constants){auto n=kv.second.getAsNumber();if(!n)throw AirError("constant value");air.fc[std::stoi(kv.first.str())]={*n};}
      if(auto *constants=test->getObject("entry_constants"))for(auto &kv:*constants){std::vector<double> values;
        if(auto *array=kv.second.getAsArray()){for(auto &v:*array)values.push_back(v.getAsNumber().value_or(0));}
        else values.push_back(kv.second.getAsNumber().value_or(0));
        air.fc[std::stoi(kv.first.str())]=std::move(values);}
      shader=air_frontend((root+"/"+text(*test,"entry_air")).c_str(),air,&options);
      lowerCasePixelSamplers(shader,*test);
      bool kernelCase=test->getArray("storage_images") || test->getArray("textures") || tile.attachment;
      for(const auto &binding:shader.bindings)if(binding.used){
        if(binding.kind=="storage_texture" && test->getObject("storage_image") && unsigned(binding.slot)==number(*test->getObject("storage_image"),"slot"))continue;
        // Kernel cases validate storage images, textures and samplers in their own setup.
        if(kernelCase && (binding.kind=="storage_texture" || binding.kind=="texture" || binding.kind=="sampler" || binding.kind=="constexpr_sampler"))continue;
        if(binding.kind!="device_buffer" && binding.kind!="ubo")throw AirError("N3 binding unsupported: "+binding.kind);
        if(binding.metal_index<0 || binding.metal_index>=(kernelCase || wideTable?31:8) || !buffers.count(binding.metal_index))throw AirError("missing N3 buffer");
      }
      auto *n=shader.nir;n->info.workgroup_size[0]=group;n->info.workgroup_size[1]=n->info.workgroup_size[2]=1;n->info.workgroup_size_variable=false;tile.specialize(n);
      if(auto *size=test->getArray("group_size")) {
        if(tile.enabled || size->size()!=3)throw AirError("group_size requires three dimensions without implicit tiles");
        for(unsigned i=0;i<3;i++)n->info.workgroup_size[i]=(*size)[i].getAsInteger().value_or(0);
        if(uint64_t(n->info.workgroup_size[0])*n->info.workgroup_size[1]*n->info.workgroup_size[2]!=group)throw AirError("group_size must multiply to group");
      }
      if(kernelCase) {
        if(test->getObject("storage_image"))throw AirError("storage_image and storage_images are exclusive");
        if(container){kernel.dset=2;kernel.bindingBase=BSN_BINDING_STORAGE0;kernelTextures.plugin=true;}
        kernel.setup(root,*test,tile,shader);
        if(test->getArray("textures")){kernelTextures.descriptorSet=1;kernelTextures.stages=VK_SHADER_STAGE_COMPUTE_BIT;
          kernelTextures.pipelineStage=VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;kernelTextures.setup(root,*test,shader);}
        if(test->getString("half_contraction").value_or("none")=="fma")contractHalfMultiplyAdd(n);
        auto layout=test->getString("quad_layout").value_or("linear");
        if(layout=="2x2")lowerQuadBlockLayout(n,true);else if(layout!="linear")throw AirError("quad_layout");
      }
      n->info.min_subgroup_size=d.subgroups.minSubgroupSize;n->info.max_subgroup_size=d.subgroups.maxSubgroupSize;
      if(container) {
        if(!kernelCase){storage.dset=2;storage.setup(root,*test,shader);}
        kernelContainer.adapt(shader,0);
        std::map<unsigned,VkImageView> views;for(auto &[slot,image]:kernelTextures.images)views[slot]=image.view;
        kernelSet.build(kernelContainer.side,VK_SHADER_STAGE_COMPUTE_BIT,buffers,views,kernelTextures.samplers);
        noSet.build(nullptr,VK_SHADER_STAGE_COMPUTE_BIT,{},{},{});
        kernelContainer.stage(stage);
      } else if(kernelCase || wideTable) {
        std::array<uint64_t,32> entries={};for(auto &[slot,buffer]:buffers)entries[slot]=buffer.address;
        if(n->constant_data_size)entries[31]=d.allocate(Bytes((uint8_t *)n->constant_data,(uint8_t *)n->constant_data+n->constant_data_size)).address;
        kernelTable=d.allocate(Bytes((uint8_t *)entries.data(),(uint8_t *)entries.data()+sizeof(entries)));addresses={};addresses[0]=kernelTable.address;
        storage.setup(root,*test,shader);adapt(n,shader,0);
      } else {
      if(n->constant_data_size)addresses[8]=d.allocate(Bytes((uint8_t *)n->constant_data,(uint8_t *)n->constant_data+n->constant_data_size)).address;
      storage.setup(root,*test,shader);adapt(n,shader);
      }if(!container){nir_info.nir=n;stage.pNext=&nir_info;stage.pName=nir_shader_get_entrypoint(n)->function->name;}
    }
    uint64_t frontendNs=ns(frontendStart,now());
    VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(addresses)};
    VkPipelineLayoutCreateInfo li{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};li.pushConstantRangeCount=1;li.pPushConstantRanges=&range;
    VkDescriptorSetLayout kernelSets[2]={kernel.layout,kernelTextures.layout};
    if(storage.layout){li.setLayoutCount=1;li.pSetLayouts=&storage.layout;}
    else if(kernel.layout){li.setLayoutCount=kernelTextures.layout?2:1;li.pSetLayouts=kernelSets;}
    else if(kernelTextures.layout){   // sampled textures only: an empty set 0 where the storage images would be
      VkDescriptorSetLayoutCreateInfo ei{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
      check(vkCreateDescriptorSetLayout(d.device,&ei,nullptr,&kernelSets[0]),"empty kernel set layout");
      li.setLayoutCount=2;li.pSetLayouts=kernelSets;}
    VkPushConstantRange dispatchRange{VK_SHADER_STAGE_COMPUTE_BIT,0,BSN_DISPATCH_PC_BYTES};
    VkDescriptorSetLayout pluginSets[3]={kernelSet.layout,noSet.layout,kernel.layout?kernel.layout:storage.layout};
    if(container){li.pPushConstantRanges=&dispatchRange;li.setLayoutCount=pluginSets[2]?3:1;li.pSetLayouts=pluginSets;}
    VkPipelineLayout layout;check(vkCreatePipelineLayout(d.device,&li,nullptr,&layout),"pipeline layout");
    VkComputePipelineCreateInfo pi{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};pi.stage=stage;pi.layout=layout;
    VkPipelineCache cache=VK_NULL_HANDLE;VkQueryPool queries=VK_NULL_HANDLE;
    VkPipelineCreationFeedback firstFeedback{},repeatFeedback{};
    VkPipelineCreationFeedbackCreateInfo feedback{VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO};
    if(timing) {
      if(!d.timestampBits)throw AirError("compute queue timestamps unavailable");
      VkPipelineCacheCreateInfo ci{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
      check(vkCreatePipelineCache(d.device,&ci,nullptr,&cache),"timing pipeline cache");
      feedback.pPipelineCreationFeedback=&firstFeedback;pi.pNext=&feedback;
      VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};qi.queryType=VK_QUERY_TYPE_TIMESTAMP;qi.queryCount=2;
      check(vkCreateQueryPool(d.device,&qi,nullptr,&queries),"timing query pool");
    }
    auto pipelineStart=now();
    VkPipeline pipeline;check(vkCreateComputePipelines(d.device,cache,1,&pi,nullptr,&pipeline),"compute pipeline");
    uint64_t firstPipelineNs=ns(pipelineStart,now()),repeatPipelineNs=0;
    if(timing) {
      feedback.pPipelineCreationFeedback=&repeatFeedback;pipelineStart=now();VkPipeline repeated;
      check(vkCreateComputePipelines(d.device,cache,1,&pi,nullptr,&repeated),"repeated compute pipeline");
      repeatPipelineNs=ns(pipelineStart,now());
      vkDestroyPipeline(d.device,pipeline,nullptr);pipeline=repeated;
    }
    VkCommandPoolCreateInfo pool_info{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};pool_info.queueFamilyIndex=d.family;
    VkCommandPool pool;check(vkCreateCommandPool(d.device,&pool_info,nullptr,&pool),"command pool");
    VkCommandBufferAllocateInfo alloc{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};alloc.commandPool=pool;alloc.level=VK_COMMAND_BUFFER_LEVEL_PRIMARY;alloc.commandBufferCount=1;
    VkCommandBuffer command;check(vkAllocateCommandBuffers(d.device,&alloc,&command),"command buffer");
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};check(vkBeginCommandBuffer(command,&begin),"begin");
    VkMemoryBarrier before{VK_STRUCTURE_TYPE_MEMORY_BARRIER};before.srcAccessMask=VK_ACCESS_HOST_WRITE_BIT;before.dstAccessMask=VK_ACCESS_SHADER_READ_BIT|VK_ACCESS_SHADER_WRITE_BIT;
    vkCmdPipelineBarrier(command,VK_PIPELINE_STAGE_HOST_BIT,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,0,1,&before,0,nullptr,0,nullptr);
    vkCmdBindPipeline(command,VK_PIPELINE_BIND_POINT_COMPUTE,pipeline);
    if(container){uint32_t offset=0;vkCmdBindDescriptorSets(command,VK_PIPELINE_BIND_POINT_COMPUTE,layout,0,1,&kernelSet.set,kernelSet.table?1:0,&offset);}
    else vkCmdPushConstants(command,layout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(addresses),addresses.data());
    storage.before(command,layout);
    if(kernelTextures.layout || !kernelTextures.images.empty())kernelTextures.transfer(command);
    kernel.before(command,layout);
    if(kernelTextures.set)vkCmdBindDescriptorSets(command,VK_PIPELINE_BIND_POINT_COMPUTE,layout,1,1,&kernelTextures.set,0,nullptr);
    // Container ingress: the dispatch push constants of the whole grid (one dispatch, no split).
    auto dispatch=[&](uint32_t x,uint32_t y,uint32_t z){
      if(container){uint32_t g[3]={x,y,z};auto pc=dispatchPushConstants(g,shader.nir->info.workgroup_size);
        vkCmdPushConstants(command,layout,VK_SHADER_STAGE_COMPUTE_BIT,0,BSN_DISPATCH_PC_BYTES,pc.data());}
      vkCmdDispatch(command,x,y,z);
    };
    if(timing) {
      vkCmdResetQueryPool(command,queries,0,2);
      vkCmdWriteTimestamp(command,VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,queries,0);
    }
    for(unsigned pass=0;pass<tile.passes;pass++) {
      if(pass) {
        VkMemoryBarrier between{VK_STRUCTURE_TYPE_MEMORY_BARRIER};between.srcAccessMask=VK_ACCESS_SHADER_WRITE_BIT;
        between.dstAccessMask=VK_ACCESS_SHADER_READ_BIT|VK_ACCESS_SHADER_WRITE_BIT;
        vkCmdPipelineBarrier(command,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,0,1,&between,0,nullptr,0,nullptr);
      }
      if(auto *grid=test->getArray("grid")) {
        if(tile.enabled || grid->size()!=3)throw AirError("grid requires three dimensions without implicit tiles");
        uint32_t g[3];uint64_t total=group;for(unsigned i=0;i<3;i++){g[i]=(*grid)[i].getAsInteger().value_or(0);total*=g[i];}
        if(total!=threads)throw AirError("grid and group_size must cover threads");
        dispatch(g[0],g[1],g[2]);
      } else dispatch(tile.enabled?tile.columns:threads/group,tile.enabled?tile.rows:1,1);
    }
    if(timing)vkCmdWriteTimestamp(command,VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,queries,1);
    storage.after(command);kernel.after(command);
    VkMemoryBarrier after{VK_STRUCTURE_TYPE_MEMORY_BARRIER};after.srcAccessMask=VK_ACCESS_SHADER_WRITE_BIT;after.dstAccessMask=VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(command,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_PIPELINE_STAGE_HOST_BIT,0,1,&after,0,nullptr,0,nullptr);
    check(vkEndCommandBuffer(command),"end");
    VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};VkFence fence;check(vkCreateFence(d.device,&fi,nullptr,&fence),"fence");
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};submit.commandBufferCount=1;submit.pCommandBuffers=&command;
    check(vkQueueSubmit(d.queue,1,&submit,fence),"submit");
    VkResult waited=vkWaitForFences(d.device,1,&fence,VK_TRUE,30000000000ull);
    if(waited!=VK_SUCCESS) {
      // Do not free possibly in-flight resources after a timeout. End this
      // per-case process; the runner stops further submissions on failure.
      fprintf(stderr,"N3: wait: VkResult %d\n",waited);
      std::_Exit(2);
    }
    Bytes kernelOutput=kernel.outputs();
    const Buffer *output=storage.image?&storage.output:kernel.enabled()?nullptr:&buffers.at(number(*test,"output_slot"));
    const uint8_t *outputBytes=output?(const uint8_t *)output->mapped:kernelOutput.data();size_t outputSize=output?output->size:kernelOutput.size();
    std::ofstream file(argv[3],std::ios::binary);file.write((const char *)outputBytes,outputSize);if(!file)throw AirError("output write");
    printf("completed %s route=%s bytes=%zu\n",text(*test,"id").c_str(),argc==5?"SPIR-V":container?"container":"direct-NIR",outputSize);
    if(timing) {
      uint64_t ticks[2]={};check(vkGetQueryPoolResults(d.device,queries,0,2,sizeof(ticks),ticks,sizeof(uint64_t),VK_QUERY_RESULT_64_BIT),"timing query results");
      uint64_t mask=d.timestampBits==64?UINT64_MAX:((uint64_t(1)<<d.timestampBits)-1);
      double gpuNs=double((ticks[1]-ticks[0])&mask)*d.properties.limits.timestampPeriod;
      printf("timing={\"frontend_prepare_ns\":%llu,\"first_pipeline_ns\":%llu,\"repeat_pipeline_ns\":%llu,\"first_feedback_flags\":%u,\"repeat_feedback_flags\":%u,\"gpu_interval_ns\":%.3f,\"timestamp_valid_bits\":%u,\"timestamp_period_ns\":%.9g}\n",
             (unsigned long long)frontendNs,(unsigned long long)firstPipelineNs,(unsigned long long)repeatPipelineNs,
             firstFeedback.flags,repeatFeedback.flags,gpuNs,d.timestampBits,d.properties.limits.timestampPeriod);
      vkDestroyQueryPool(d.device,queries,nullptr);vkDestroyPipelineCache(d.device,cache,nullptr);
    }
    vkDestroyFence(d.device,fence,nullptr);vkDestroyCommandPool(d.device,pool,nullptr);vkDestroyPipeline(d.device,pipeline,nullptr);vkDestroyPipelineLayout(d.device,layout,nullptr);
    if(module)vkDestroyShaderModule(d.device,module,nullptr);if(shader.nir)ralloc_free(shader.nir);glsl_type_singleton_decref();return 0;
  }catch(const std::exception &error){fprintf(stderr,"N3: %s\n",error.what());return 2;}
}
