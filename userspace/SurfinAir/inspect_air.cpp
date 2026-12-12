// Read AIR through LLVM's parser, without specializing or executing it.
#include "llvm/Bitcode/BitcodeReader.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Operator.h"
#include "llvm/Support/JSON.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/raw_ostream.h"
#include <map>
#include <set>

using namespace llvm;

static json::Value metadata(const Metadata *value, std::set<const Metadata *> &active) {
  if (!value) return nullptr;
  if (auto *s = dyn_cast<MDString>(value)) return s->getString().str();
  if (auto *v = dyn_cast<ValueAsMetadata>(value)) {
    if (auto *i = dyn_cast<ConstantInt>(v->getValue())) return i->getSExtValue();
    std::string text;
    raw_string_ostream stream(text);
    v->getValue()->printAsOperand(stream, false);
    return text;
  }
  if (auto *node = dyn_cast<MDNode>(value)) {
    if (!active.insert(value).second) return "<recursive-metadata>";
    json::Array result;
    for (auto &operand : node->operands()) result.push_back(metadata(operand.get(), active));
    active.erase(value);
    return result;
  }
  return "<unhandled-metadata>";
}

int main(int argc, char **argv) {
  if (argc != 3) { errs() << "usage: inspect-air AIR ENTRY\n"; return 2; }
  auto buffer = MemoryBuffer::getFile(argv[1]);
  if (!buffer) { errs() << "cannot read AIR\n"; return 2; }
  LLVMContext context;
  auto parsed = parseBitcodeFile((*buffer)->getMemBufferRef(), context);
  if (!parsed) { errs() << toString(parsed.takeError()) << '\n'; return 2; }
  auto &module = **parsed;
  auto *entry = module.getFunction(argv[2]);
  if (!entry || entry->isDeclaration()) { errs() << "entry not defined\n"; return 2; }
  std::map<std::string, int64_t> opcodes, calls, signatures;
  std::map<std::string, std::map<std::string, int64_t>> callFlags;
  json::Array bodies;
  int64_t indirect = 0;
  for (auto &function : module) {
    if (function.isDeclaration()) continue;
    bodies.push_back(function.getName().str());
    for (auto &block : function) for (auto &instruction : block) {
      opcodes[instruction.getOpcodeName()]++;
      std::string type;
      raw_string_ostream stream(type);
      instruction.getType()->print(stream);
      signatures[std::string(instruction.getOpcodeName()) + ":" + type]++;
      if (auto *call = dyn_cast<CallBase>(&instruction)) {
        if (auto *callee = dyn_cast<Function>(call->getCalledOperand()->stripPointerCasts()))
        {
          calls[callee->getName().str()]++;
          // Floating-point calls record their fast-math flags: nsz, for example,
          // makes the sign of a zero result unspecified.
          if (auto *fp = dyn_cast<FPMathOperator>(call)) {
            std::string flags;
            if (fp->isFast()) flags = "fast";
            else for (auto [set, name] : {std::pair{fp->hasNoNaNs(), "nnan"}, {fp->hasNoInfs(), "ninf"}, {fp->hasNoSignedZeros(), "nsz"},
                                          {fp->hasAllowReciprocal(), "arcp"}, {fp->hasAllowContract(), "contract"},
                                          {fp->hasApproxFunc(), "afn"}, {fp->hasAllowReassoc(), "reassoc"}})
              if (set) flags += (flags.empty() ? "" : " ") + std::string(name);
            callFlags[callee->getName().str()][flags.empty() ? "strict" : flags]++;
          }
        }
        else indirect++;
      }
    }
  }
  json::Object opcode_json, call_json, signature_json, air;
  for (auto &[key, count] : opcodes) opcode_json[key] = count;
  for (auto &[key, count] : calls) call_json[key] = count;
  for (auto &[key, count] : signatures) signature_json[key] = count;
  json::Object flag_json;
  for (auto &[callee, sets] : callFlags) { json::Object row; for (auto &[flags, count] : sets) row[flags] = count; flag_json[callee] = std::move(row); }
  std::set<const Metadata *> active;
  for (const char *name : {"air.function_constants", "air.vertex", "air.fragment", "air.kernel"}) {
    if (auto *node = module.getNamedMetadata(name)) {
      json::Array records;
      for (auto *operand : node->operands()) records.push_back(metadata(operand, active));
      air[name] = std::move(records);
    }
  }
  json::Object result{{"schema", 1}, {"entry", argv[2]},
    {"scope", "all defined functions in the extracted AIR module; unspecialized, including dead code"},
    {"defined_functions", std::move(bodies)}, {"opcodes", std::move(opcode_json)},
    {"opcode_result_types", std::move(signature_json)}, {"direct_callees", std::move(call_json)},
    {"direct_callee_fast_math", std::move(flag_json)},
    {"indirect_calls", indirect}, {"air_metadata", std::move(air)}};
  outs() << json::Value(std::move(result)) << '\n';
}
