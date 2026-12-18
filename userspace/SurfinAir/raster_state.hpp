// Captured raster state shared by the CPU and Intel test adapters.
#include <cmath>
struct RasterState {float x=0,y=0,width,height,near=0,far=1;unsigned sx=0,sy=0,sw,sh;};
static RasterState rasterState(const llvm::json::Object &test,unsigned width,unsigned height) {
  RasterState r;r.width=width;r.height=height;r.sw=width;r.sh=height;
  if(auto *values=test.getArray("viewport")) {
    if(values->size()!=6)throw AirError("viewport requires six values");
    float *fields[]={&r.x,&r.y,&r.width,&r.height,&r.near,&r.far};
    for(unsigned i=0;i<6;i++){auto v=(*values)[i].getAsNumber();if(!v || !std::isfinite(*v))throw AirError("viewport finite value");*fields[i]=*v;}
    if(r.width<=0 || r.height<=0 || r.near<0 || r.near>1 || r.far<0 || r.far>1)throw AirError("viewport extent/depth");
  }
  if(auto *values=test.getArray("scissor")) {
    if(values->size()!=4)throw AirError("scissor requires four values");
    unsigned *fields[]={&r.sx,&r.sy,&r.sw,&r.sh};
    for(unsigned i=0;i<4;i++){auto v=(*values)[i].getAsInteger();if(!v || *v<0 || uint64_t(*v)>UINT32_MAX)throw AirError("scissor integer");*fields[i]=*v;}
    if(r.sx>width || r.sy>height || r.sw>width-r.sx || r.sh>height-r.sy)throw AirError("scissor extent");
  }
  return r;
}
