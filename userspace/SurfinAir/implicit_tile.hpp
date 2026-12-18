// Standalone attachment-backed tile dispatch. The storage-image profile is
// single-sample RGBA16Float attachment0, full tiles, load/store, no render draws.
// The attachment profile reads a separate RGBA16Float copy of a replayed render
// attachment, with a tile size independent of the threads per tile, so other
// storage images can be bound beside it.
#pragma once
struct ImplicitTile {
  bool enabled=false,attachment=false;unsigned width=0,height=0,columns=0,rows=0,passes=1,slot=0,threadsX=0,threadsY=0;
  unsigned attachmentWidth=0,attachmentHeight=0;std::string input;
  explicit ImplicitTile(const llvm::json::Object &test) {
    auto *tile=test.getObject("implicit_tile");if(!tile)return;enabled=true;
    width=number(*tile,"width");height=number(*tile,"height");
    if(auto *backing=tile->getObject("attachment")) {
      attachment=true;passes=1;slot=number(*backing,"slot");input=text(*backing,"input");
      attachmentWidth=number(*backing,"width");attachmentHeight=number(*backing,"height");
      auto *threads=tile->getArray("threads_per_tile");
      if(!threads || threads->size()!=2)throw AirError("implicit tile attachment requires threads_per_tile");
      threadsX=(*threads)[0].getAsInteger().value_or(0);threadsY=(*threads)[1].getAsInteger().value_or(0);
      if(!width || !height || width>1024 || height>1024 || !threadsX || !threadsY || threadsX*threadsY>1024 || slot>=16 ||
         !attachmentWidth || !attachmentHeight || attachmentWidth%width || attachmentHeight%height)
        throw AirError("implicit tile attachment requires complete tiles and bounded threads");
      columns=attachmentWidth/width;rows=attachmentHeight/height;return;
    }
    auto *image=test.getObject("storage_image");
    if(!image || image->getString("format")!="rgba16float" || image->getArray("mip_inputs"))
      throw AirError("implicit tile requires one RGBA16Float attachment");
    passes=number(*tile,"passes");
    unsigned w=number(*image,"width"),h=number(*image,"height");slot=number(*image,"slot");
    if(!width || !height || width>1024 || height>1024 || width*height>1024 || !passes || slot>=16 ||
       !w || !h || w%width || h%height || number(test,"group")!=width*height || uint64_t(number(test,"threads"))!=uint64_t(w)*h)
      throw AirError("implicit tile requires complete 2D groups and positive passes");
    columns=w/width;rows=h/height;threadsX=width;threadsY=height;
  }
  void configure(AirOptions &options) const {
    if(!enabled)return;
    options.imageblockWidth=width;options.imageblockHeight=height;options.implicitImageblockSlot=slot;
    if(attachment)options.storageFormat[slot]=AIR_STORAGE_FLOAT16;
  }
  void specialize(nir_shader *shader) const {
    if(!enabled)return;
    shader->info.workgroup_size[0]=threadsX;shader->info.workgroup_size[1]=threadsY;shader->info.workgroup_size[2]=1;
  }
};
