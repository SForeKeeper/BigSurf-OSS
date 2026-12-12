#ifndef TYPECOVER_INPUT_SESSION_HPP
#define TYPECOVER_INPUT_SESSION_HPP

#include "InputReportLayout.hpp"

namespace TypeCover {
// Callers serialize open/deliver/close under the same command gate. A delivery
// consumes its borrowed bytes before returning; no pending packet can be lost
// when another callback arrives or retained after close.
class InputSession {
    bool opened {false};
public:
    void open() { opened = true; }
    template <typename Consumer>
    bool deliver(const InputReportLayout& layout, const uint8_t* bytes, size_t length, Consumer consume) {
        if (!opened || !layout.accepts(bytes, length)) return false;
        consume(bytes, length);
        return true;
    }
    template <typename Release>
    void close(Release release) {
        if (!opened) return;
        opened = false;
        release();
    }
    bool isOpen() const { return opened; }
};
}
#endif
