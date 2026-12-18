// A case's linked functions (#105 N4): "linked": [{symbol, function, air}] as run_cpu.py / run_intel.py resolve them,
// the AIR file of each linked function's metallib entry. Included after Bytes, read and text.
static void caseLinkedFunctions(const std::string &prefix, const llvm::json::Object &test, AirOptions &o) {
  auto *list = test.getArray("linked");
  if (!list) return;
  for (auto &value : *list) {
    auto *l = value.getAsObject();
    if (!l) throw AirError("linked entry");
    Bytes b = read(prefix + text(*l, "air"));   // prefix: the corpus directory and a slash when read() takes full paths
    o.linked.push_back({text(*l, "symbol"), text(*l, "function"), std::string(b.begin(), b.end())});
  }
}
