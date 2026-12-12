// Compile-only base-variant census. No GPU execution or backend acceptance.
#include "frontend/air2nir.h"
#include "llvm/Support/JSON.h"
#include <cstdio>
#include <fstream>
#include <iterator>

int main(int argc, char **argv) {
  if (argc < 3 || argc > 5) {
    fprintf(stderr, "usage: compile-air AIR ENTRY [CONSTANTS_JSON_BY_INDEX [RESOURCE_PROFILE_JSON]]\n");
    return 2;
  }
  glsl_type_singleton_init_or_ref();
  try {
    static const nir_shader_compiler_options options = {};
    AirOptions air;
    air.entry = argv[2];
    if (argc >= 4) {
      auto parsed = llvm::json::parse(argv[3]);
      if (!parsed) throw AirError(llvm::toString(parsed.takeError()));
      auto *constants = parsed->getAsObject();
      if (!constants) throw AirError("constants must be an object keyed by index");
      for (auto &pair : *constants) {
        unsigned index;
        if (llvm::StringRef(pair.first.str()).getAsInteger(10, index) || index > INT32_MAX)
          throw AirError("invalid constant index");
        std::vector<double> values;
        if (auto *array = pair.second.getAsArray()) {
          if (array->empty()) throw AirError("empty constant vector");
          for (auto &value : *array) {
            auto number = value.getAsNumber();
            if (!number) throw AirError("constant components must be numbers");
            values.push_back(*number);
          }
        } else {
          auto number = pair.second.getAsNumber();
          if (!number) throw AirError("constant must be a number or numeric vector");
          values.push_back(*number);
        }
        air.fc[index] = std::move(values);
      }
    }
    if(argc==5) {
      auto parsed=llvm::json::parse(argv[4]);
      if(!parsed)throw AirError(llvm::toString(parsed.takeError()));
      auto *profile=parsed->getAsObject();if(!profile)throw AirError("resource profile must be an object");
      auto integer=[](const llvm::json::Value &value,uint64_t maximum,const char *field) {
        auto n=value.getAsInteger();if(!n || *n<0 || uint64_t(*n)>maximum)throw AirError(std::string("invalid profile ")+field);
        return uint32_t(*n);
      };
      for(auto &field:*profile) {
        if(field.first=="imageblock") {
          auto *block=field.second.getAsObject();if(!block)throw AirError("profile imageblock must be an object");
          if(!block->get("width") || !block->get("height"))throw AirError("profile imageblock requires width and height");
          for(auto &item:*block) {
            if(item.first=="width")air.imageblockWidth=integer(item.second,UINT32_MAX,"imageblock width");
            else if(item.first=="height")air.imageblockHeight=integer(item.second,UINT32_MAX,"imageblock height");
            else if(item.first=="implicit_slot")air.implicitImageblockSlot=integer(item.second,15,"implicit slot");
            else throw AirError("unknown imageblock profile field: "+item.first.str());
          }
        } else if(field.first=="storage_formats") {
          auto *formats=field.second.getAsObject();if(!formats)throw AirError("profile storage_formats must be an object");
          for(auto &item:*formats) {
            unsigned slot;if(llvm::StringRef(item.first.str()).getAsInteger(10,slot) || slot>=16)
              throw AirError("invalid profile storage format slot");
            auto format=item.second.getAsString();
            if(format=="rgba16float")air.storageFormat[slot]=AIR_STORAGE_FLOAT16;
            else if(format=="rgba32float")air.storageFormat[slot]=AIR_STORAGE_FLOAT32;
            else if(format=="rgba8unorm" || format=="bgra8unorm")air.storageFormat[slot]=AIR_STORAGE_UNORM8;
            else throw AirError("unsupported profile storage format");
          }
        } else if(field.first=="plugin_contract") {
          // The Metal plugin's contract, as bsn_compile sets it (frontend/bsn.cpp): constant buffer(n) is address-table
          // entry n (n <= 30), 128 textures, threads_per_grid from the dispatch. Without it the census checks the
          // generic ABI v6 contract (UBO 0..15), which the plugin route never compiles under.
          auto enabled=field.second.getAsBoolean();if(!enabled)throw AirError("profile plugin_contract must be boolean");
          air.pluginAddressTable=air.gridSizeIntrinsic=*enabled;
        } else if(field.first=="coherent_framebuffer_fetch") {
          auto enabled=field.second.getAsBoolean();if(!enabled)throw AirError("profile coherent framebuffer fetch must be boolean");
          air.coherentFramebufferFetch=*enabled;
        } else if(field.first=="linked") {
          // The pipeline's linked functions that resolve the entry's visible-function references, as the plugin passes
          // them to bsn_compile (bsn_options.linked): [{"air": module file, "function": name in it, "symbol": the name
          // the references use}].
          auto *list=field.second.getAsArray();if(!list)throw AirError("profile linked must be an array");
          for(auto &item:*list) {
            auto *l=item.getAsObject();if(!l)throw AirError("profile linked entry must be an object");
            auto path=l->getString("air"),function=l->getString("function"),symbol=l->getString("symbol");
            if(!path || !function || !symbol)throw AirError("profile linked entry requires air, function and symbol");
            std::ifstream in(path->str(),std::ios::binary);
            std::string bitcode((std::istreambuf_iterator<char>(in)),std::istreambuf_iterator<char>());
            if(!in.good() && !in.eof())throw AirError("cannot read linked AIR "+path->str());
            if(bitcode.empty())throw AirError("empty linked AIR "+path->str());
            air.linked.push_back({symbol->str(),function->str(),std::move(bitcode)});
          }
        } else throw AirError("unknown resource profile field: "+field.first.str());
      }
    }
    auto result = air_frontend(argv[1], air, &options);
    nir_validate_shader(result.nir, "base-variant census");
    printf("stage=%u bindings=%zu constants=%zu\n", result.nir->info.stage,
           result.bindings.size(), result.fcs.size());
    ralloc_free(result.nir);
    glsl_type_singleton_decref();
    return 0;
  } catch (const std::exception &error) {
    fprintf(stderr, "%s\n", error.what());
    glsl_type_singleton_decref();
    return 2;
  }
}
