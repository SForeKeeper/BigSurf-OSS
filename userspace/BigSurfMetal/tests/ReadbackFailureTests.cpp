#include <cassert>
#include <cstdint>
#include <cstring>
#include <cstddef>
#include "nvmtl_dirty_rect.h"
struct nvk_queue{}; struct nvk_image {size_t bpp;uint32_t w,h,bw,bh;int layout;int img;}; struct nvk_buffer{int buf;void *map;};struct nvk_cmdbuf{int cb;};
using VkImage=int;using VkImageLayout=int;struct VkImageSubresourceRange {int a,b,c,d,e;};
struct VkImageMemoryBarrier {int a;void*b;int srcAccessMask,dstAccessMask,oldLayout,newLayout,g,h,i;VkImageSubresourceRange j;};
struct VkBufferImageCopy {int a,b,c;struct {int a,b,c,d;} sub;struct {int a,b,c;} origin;struct {uint32_t a,b,c;} extent;};
#define VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER 1
#define VK_ACCESS_MEMORY_WRITE_BIT 1
#define VK_ACCESS_MEMORY_READ_BIT 2
#define VK_ACCESS_TRANSFER_READ_BIT 4
#define VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL 1
#define VK_IMAGE_LAYOUT_UNDEFINED 0
#define VK_QUEUE_FAMILY_IGNORED 0
#define VK_PIPELINE_STAGE_ALL_COMMANDS_BIT 1
#define VK_PIPELINE_STAGE_TRANSFER_BIT 2
#define nvlog(...) ((void)0)
static int failure;static unsigned char staging[32];
void nvmtl_vk_image_upload_barrier(nvk_image*){} void nvmtl_vk_tex_park_use(void*,nvk_image*){} uint32_t nvmtl_blocks(uint32_t x,uint32_t){return x;}
int nvmtl_vk_stage(nvk_queue*,size_t,int readback,nvk_buffer*b){assert(readback);b->buf=1;b->map=staging;return failure==1;}
int nvmtl_vk_cmd_begin(nvk_queue*,nvk_cmdbuf*){return failure==2;} int nvmtl_barrier_aspect(nvk_image*){return 1;}int nvmtl_copy_aspect(nvk_image*){return 1;}
static VkImageMemoryBarrier barriers[2];
static unsigned barrierCount;
void nvmtl_vk_cmd_abandon(nvk_cmdbuf*) {}
void pvkCmdPipelineBarrier(int,int,int,int,int,void*,int,void*,int,VkImageMemoryBarrier* barrier) {
    if (barrierCount < 2) barriers[barrierCount++] = *barrier;
}
void pvkCmdCopyImageToBuffer(int,int,int,int,int,VkBufferImageCopy*){} int nvmtl_vk_submit_wait(nvk_cmdbuf*){return failure==3;}
// ACTUAL_METHOD
int main(){nvk_queue q;nvk_image image{4,3,2,1,1,0,1};unsigned char output[32];for(int i=0;i<24;i++)staging[i]=i+1;
 for(int f=1;f<=3;f++){failure=f;std::memset(output,0xa5,sizeof output);assert(nvmtl_vk_image_read(&q,&image,output,16)!=0);for(auto c:output)assert(c==0xa5);}
 failure=0;std::memset(output,0xa5,sizeof output);assert(nvmtl_vk_image_read(&q,&image,output,16)==0);for(int i=0;i<12;i++){assert(output[i]==i+1);assert(output[16+i]==i+13);}for(int i=12;i<16;i++){assert(output[i]==0xa5);assert(output[16+i]==0xa5);}
 // A rect readback writes its texels at their place in the surface and nothing else.
 std::memset(output,0xa5,sizeof output);assert(nvmtl_vk_image_read_rect(&q,&image,output,16,1,1,2,1)==0);
 for(int i=0;i<32;i++)assert(output[i]==(i>=20&&i<28?i-19:0xa5));
 // Diagnostics copy into independent storage and return the image to its original layout.
 image.layout = 2;
 barrierCount = 0;
 std::memset(output, 0xa5, sizeof output);
 assert(nvmtl_vk_image_read_preserving_layout(&q, &image, output, 12) == 0);
 assert(barrierCount == 2 && barriers[0].oldLayout == 2 && barriers[0].newLayout == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
 assert(barriers[1].oldLayout == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL && barriers[1].newLayout == 2 && image.layout == 2);
 for (int i = 0; i < 24; ++i) assert(output[i] == i + 1);
 // Dirty-rect selection: union of draws/copies, clamped to the image; first publication, block formats and a
 // rect covering everything read the whole image.
 unsigned reg[4];nvmtl_rect d=nvmtl_rect_empty();
 assert(nvmtl_publish_region(d,1,100,100,1,1,reg)==0);
 assert(nvmtl_publish_region(d,0,100,100,1,1,reg)==2);
 nvmtl_rect_union(&d,nvmtl_rect_xywh(10,10,5,5));nvmtl_rect_union(&d,nvmtl_rect_xywh(0,20,3,3));nvmtl_rect_union(&d,nvmtl_rect_xywh(50,50,0,9));
 assert(nvmtl_publish_region(d,1,100,100,1,1,reg)==1&&reg[0]==0&&reg[1]==10&&reg[2]==15&&reg[3]==13);
 assert(nvmtl_publish_region(d,1,100,100,4,4,reg)==2);
 assert(nvmtl_publish_region(nvmtl_rect_xywh(90,90,50,50),1,100,100,1,1,reg)==1&&reg[0]==90&&reg[1]==90&&reg[2]==10&&reg[3]==10);
 assert(nvmtl_publish_region(nvmtl_rect_xywh(200,0,5,5),1,100,100,1,1,reg)==0);
 nvmtl_rect_union(&d,nvmtl_rect_full());assert(nvmtl_publish_region(d,1,100,100,1,1,reg)==2);
}
