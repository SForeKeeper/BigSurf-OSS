// SPDX-License-Identifier: MIT
// Host ResultSink: builds a property tree with std::map/std::vector and prints it as the plist that
// `ioreg -a -r -c BigSurfXe -d 1` returns (an array holding the service's dictionary). Dictionary keys are
// printed in byte order, as CoreFoundation sorts ASCII keys.
#ifndef BSXE_TESTS_HOSTSINK_HPP
#define BSXE_TESTS_HOSTSINK_HPP

#include "../../glue/core/ResultSink.hpp"

#include <cstdint>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

namespace bsxe_test {

struct Node {
    enum Kind { Dict, Array, Number, String, Bool } kind = Dict;
    int64_t number = 0;
    std::string str;
    bool boolean = false;
    std::map<std::string, Node> dict;
    std::vector<Node> array;
};

class HostSink final : public bsxe::ResultSink {
public:
    HostSink() { stack_.push_back(&root_); }
    bool beginDict(const char *key) override { return open(key, Node::Dict); }
    bool endDict() override { return close(Node::Dict); }
    bool beginArray(const char *key) override { return open(key, Node::Array); }
    bool endArray() override { return close(Node::Array); }
    bool number(const char *key, int64_t v) override {
        Node n; n.kind = Node::Number; n.number = v; return put(key, n) != nullptr;
    }
    bool string(const char *key, const char *v) override {
        Node n; n.kind = Node::String; n.str = v ? v : ""; return put(key, n) != nullptr;
    }
    bool boolean(const char *key, bool v) override {
        Node n; n.kind = Node::Bool; n.boolean = v; return put(key, n) != nullptr;
    }
    bool balanced() const { return stack_.size() == 1 && !error_; }
    Node &root() { return root_; }

    // Service entry as ioreg shows it: identity keys plus every published property.
    std::string plist() const {
        Node entry = root_;
        auto setStr = [&](const char *k, const char *v) { Node n; n.kind = Node::String; n.str = v; entry.dict[k] = n; };
        setStr("IOClass", "BigSurfXe");
        setStr("IOObjectClass", "BigSurfXe");
        setStr("IORegistryEntryName", "BigSurfXe");
        setStr("IOProviderClass", "IOResources");
        setStr("IOMatchCategory", "BigSurfXe");
        std::ostringstream o;
        o << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
          << "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
             "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
          << "<plist version=\"1.0\">\n<array>\n";
        write(o, entry, 1);
        o << "</array>\n</plist>\n";
        return o.str();
    }

private:
    Node *put(const char *key, const Node &n) {
        Node *top = stack_.back();
        if (top->kind == Node::Dict) {
            if (!key || top->dict.count(key)) { error_ = true; return nullptr; }
            return &(top->dict[key] = n);
        }
        if (key) { error_ = true; return nullptr; }
        top->array.push_back(n);
        return &top->array.back();
    }
    bool open(const char *key, Node::Kind k) {
        Node n; n.kind = k;
        Node *p = put(key, n);
        if (!p) return false;
        stack_.push_back(p);
        return true;
    }
    bool close(Node::Kind k) {
        if (stack_.size() < 2 || stack_.back()->kind != k) { error_ = true; return false; }
        stack_.pop_back();
        return true;
    }
    static std::string escape(const std::string &s) {
        std::string r;
        for (char c : s) {
            if (c == '&') r += "&amp;";
            else if (c == '<') r += "&lt;";
            else if (c == '>') r += "&gt;";
            else r += c;
        }
        return r;
    }
    static void write(std::ostringstream &o, const Node &n, int depth) {
        std::string ind(static_cast<size_t>(depth), '\t');
        switch (n.kind) {
        case Node::Number: o << ind << "<integer>" << n.number << "</integer>\n"; break;
        case Node::String: o << ind << "<string>" << escape(n.str) << "</string>\n"; break;
        case Node::Bool: o << ind << (n.boolean ? "<true/>" : "<false/>") << "\n"; break;
        case Node::Array:
            if (n.array.empty()) { o << ind << "<array/>\n"; break; }
            o << ind << "<array>\n";
            for (const Node &c : n.array) write(o, c, depth + 1);
            o << ind << "</array>\n";
            break;
        case Node::Dict:
            if (n.dict.empty()) { o << ind << "<dict/>\n"; break; }
            o << ind << "<dict>\n";
            for (const auto &kv : n.dict) {
                o << ind << "\t<key>" << escape(kv.first) << "</key>\n";
                write(o, kv.second, depth + 1);
            }
            o << ind << "</dict>\n";
            break;
        }
    }

    Node root_;
    std::vector<Node *> stack_;
    bool error_ = false;
};

}  // namespace bsxe_test

#endif
