// Backend-independent fixed-function blend contract used by the test adapters.
struct BlendState {
  bool enabled=false;
  unsigned srcRGB=1,dstRGB=0,srcAlpha=1,dstAlpha=0,rgbOp=0,alphaOp=0;
};
static BlendState blendState(const llvm::json::Object &test) {
  BlendState result;result.enabled=test.getBoolean("blend").value_or(false);
  if(!result.enabled)return result;
  auto *state=test.getObject("blend_state");if(!state)throw AirError("blend_state required");
  auto parse=[&](const char *key,const std::vector<std::string> &names) {
    auto value=state->getString(key);if(!value)throw AirError(std::string("missing blend ")+key);
    for(unsigned i=0;i<names.size();i++)if(*value==names[i])return i;
    throw AirError(std::string("unsupported blend ")+key+": "+value->str());
  };
  const std::vector<std::string> factors={"zero","one","src_color","one_minus_src_color","dst_color","one_minus_dst_color","src_alpha","one_minus_src_alpha","dst_alpha","one_minus_dst_alpha"};
  const std::vector<std::string> operations={"add","subtract","reverse_subtract","min","max"};
  result.srcRGB=parse("src_rgb",factors);result.dstRGB=parse("dst_rgb",factors);
  result.srcAlpha=parse("src_alpha",factors);result.dstAlpha=parse("dst_alpha",factors);
  result.rgbOp=parse("rgb_op",operations);result.alphaOp=parse("alpha_op",operations);
  return result;
}
