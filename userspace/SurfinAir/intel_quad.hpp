// Offline Vulkan capture/host-resolve/replay for the experimental quad profile.
#pragma once
#include "quad_profile.hpp"
#include <memory>
struct GraphicsQuadCapture {
  Device &d;
  std::unique_ptr<QuadProfile> profile;
  Buffer storage{};
  AirFrontendResult shader;
  unsigned width=0,height=0;
  explicit GraphicsQuadCapture(Device &device):d(device){}
  ~GraphicsQuadCapture(){if(shader.nir)ralloc_free(shader.nir);}
  void lower(AirFrontendResult &fragment,const json::Object &test,unsigned w,unsigned h,bool sourceFramebufferFetch) {
    auto name=test.getString("quad_profile");if(!name)return;
    if(*name!="apple-g13-experimental")throw AirError("unknown quad profile");
    if(!d.fragmentStores || !d.geometryShader || !d.vertexStores)throw AirError("quad capture requires vertex/fragment stores and primitive IDs");
    width=w;height=h;profile=std::make_unique<QuadProfile>(fragment.nir,w,h,sourceFramebufferFetch);
    storage=d.allocate(Bytes(profile->bytes()));shader.stage=MESA_SHADER_FRAGMENT;
    shader.nir=profile->lower(fragment.nir,storage.address);adapt(shader.nir,shader,8);
  }
  void run(const VkGraphicsPipelineCreateInfo &mainInfo,const std::array<uint64_t,2> &tables,
           const std::vector<VkVertexInputBindingDescription> &bindings,const std::map<unsigned,Buffer> &vertices,
           Buffer index,VkIndexType indexType,unsigned count) {
    if(!profile)return;
    std::vector<std::array<uint32_t,3>> triangles(count/3);
    for(unsigned i=0;i<count;i++) {
      uint32_t value=i;
      if(index.buffer){unsigned size=indexType==VK_INDEX_TYPE_UINT16?2:4;value=0;memcpy(&value,(uint8_t *)index.mapped+size_t(i)*size,size);}
      triangles[i/3][i%3]=value;
    }
    uint32_t maxVertex=0;for(auto &t:triangles)for(auto v:t)maxVertex=std::max(maxVertex,v);
    auto clip=d.allocate(Bytes((size_t(maxVertex)+1)*4));
    auto *vertexInfo=static_cast<const VkPipelineShaderStageNirCreateInfoMESA *>(mainInfo.pStages[0].pNext);
    auto *vertex=QuadProfile::captureVertices(vertexInfo->nir,clip.address);
    VkPipelineShaderStageNirCreateInfoMESA vertexNir{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_NIR_CREATE_INFO_MESA};vertexNir.nir=vertex;
    VkSubpassDescription subpass{};subpass.pipelineBindPoint=VK_PIPELINE_BIND_POINT_GRAPHICS;
    VkRenderPassCreateInfo passInfo{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};passInfo.subpassCount=1;passInfo.pSubpasses=&subpass;
    VkRenderPass pass;check(vkCreateRenderPass(d.device,&passInfo,nullptr,&pass),"quad capture pass");
    VkFramebufferCreateInfo frameInfo{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};frameInfo.renderPass=pass;frameInfo.width=width;frameInfo.height=height;frameInfo.layers=1;
    VkFramebuffer frame;check(vkCreateFramebuffer(d.device,&frameInfo,nullptr,&frame),"quad capture framebuffer");
    VkPipelineShaderStageNirCreateInfoMESA nirInfo{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_NIR_CREATE_INFO_MESA};nirInfo.nir=shader.nir;
    std::array<VkPipelineShaderStageCreateInfo,2> stages={mainInfo.pStages[0],mainInfo.pStages[1]};
    stages[0].pNext=&vertexNir;
    stages[1].pNext=&nirInfo;stages[1].pName=nir_shader_get_entrypoint(shader.nir)->function->name;
    VkPipelineColorBlendStateCreateInfo blend{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    auto info=mainInfo;info.renderPass=pass;info.pStages=stages.data();info.pColorBlendState=&blend;
    VkPipeline pipeline;check(vkCreateGraphicsPipelines(d.device,VK_NULL_HANDLE,1,&info,nullptr,&pipeline),"quad capture pipeline");ralloc_free(vertex);
    VkCommandPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};poolInfo.queueFamilyIndex=d.family;
    VkCommandPool pool;check(vkCreateCommandPool(d.device,&poolInfo,nullptr,&pool),"quad capture pool");
    VkCommandBufferAllocateInfo allocation{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};allocation.commandPool=pool;allocation.level=VK_COMMAND_BUFFER_LEVEL_PRIMARY;allocation.commandBufferCount=1;
    VkCommandBuffer command;check(vkAllocateCommandBuffers(d.device,&allocation,&command),"quad capture command");
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};check(vkBeginCommandBuffer(command,&begin),"quad capture begin");
    VkMemoryBarrier host{VK_STRUCTURE_TYPE_MEMORY_BARRIER};host.srcAccessMask=VK_ACCESS_HOST_WRITE_BIT;
    host.dstAccessMask=VK_ACCESS_SHADER_READ_BIT|VK_ACCESS_SHADER_WRITE_BIT|VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT|VK_ACCESS_INDEX_READ_BIT;
    vkCmdPipelineBarrier(command,VK_PIPELINE_STAGE_HOST_BIT,VK_PIPELINE_STAGE_VERTEX_INPUT_BIT|VK_PIPELINE_STAGE_VERTEX_SHADER_BIT|VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,0,1,&host,0,nullptr,0,nullptr);
    VkRenderPassBeginInfo render{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};render.renderPass=pass;render.framebuffer=frame;render.renderArea={{0,0},{width,height}};
    vkCmdBeginRenderPass(command,&render,VK_SUBPASS_CONTENTS_INLINE);vkCmdBindPipeline(command,VK_PIPELINE_BIND_POINT_GRAPHICS,pipeline);
    for(unsigned i=0;i<2;i++)vkCmdPushConstants(command,mainInfo.layout,stages[i].stage,i*8,8,&tables[i]);
    for(auto &binding:bindings){VkDeviceSize offset=0;vkCmdBindVertexBuffers(command,binding.binding,1,&vertices.at(binding.binding).buffer,&offset);}
    if(index.buffer){vkCmdBindIndexBuffer(command,index.buffer,0,indexType);vkCmdDrawIndexed(command,count,1,0,0,0);}
    else vkCmdDraw(command,count,1,0,0);
    vkCmdEndRenderPass(command);
    VkMemoryBarrier readback{VK_STRUCTURE_TYPE_MEMORY_BARRIER};readback.srcAccessMask=VK_ACCESS_SHADER_WRITE_BIT;readback.dstAccessMask=VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(command,VK_PIPELINE_STAGE_VERTEX_SHADER_BIT|VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,VK_PIPELINE_STAGE_HOST_BIT,0,1,&readback,0,nullptr,0,nullptr);
    check(vkEndCommandBuffer(command),"quad capture end");
    VkFenceCreateInfo fenceInfo{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};VkFence fence;check(vkCreateFence(d.device,&fenceInfo,nullptr,&fence),"quad capture fence");
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};submit.commandBufferCount=1;submit.pCommandBuffers=&command;
    check(vkQueueSubmit(d.queue,1,&submit,fence),"quad capture submit");
    auto waited=vkWaitForFences(d.device,1,&fence,VK_TRUE,30000000000ull);
    if(waited!=VK_SUCCESS){fprintf(stderr,"quad capture wait: %d\n",waited);std::_Exit(2);}
    vkDestroyFence(d.device,fence,nullptr);vkDestroyCommandPool(d.device,pool,nullptr);
    vkDestroyPipeline(d.device,pipeline,nullptr);vkDestroyFramebuffer(d.device,frame,nullptr);vkDestroyRenderPass(d.device,pass,nullptr);
    // Device allocations are host coherent. The main draw's host-write barrier
    // publishes these group masks back to the fragment shader.
    profile->resolve(storage.mapped,triangles,static_cast<const uint32_t *>(clip.mapped));
  }
};
