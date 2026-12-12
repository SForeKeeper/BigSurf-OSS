// Production contact semantics and native 4F/click classification (#403/#603).
#include "../../BigSurfaceHIDDriver/BigSurfaceHIDDriver/TouchContact.hpp"
#include <cassert>
#include <cstdio>
#include <initializer_list>

using Contact = TypeCover::TouchContactValidity;
enum FingerType { Undefined, Thumb, Index, Middle, Ring, Little, Palm };
struct Button {
    bool down = false;
    bool value() { return down; }
};
struct Source {
    bool is_valid = true, is_palm = false;
    Button tip_switch;
};
struct Native {
    FingerType fingerType = Undefined;
    bool isValid = false, isTransducerActive = false;
    struct { unsigned y = 0; } currentCoordinates;
};
static Native native(const Contact& state, bool tip, unsigned index = 0) {
    Source source;
    source.is_valid = state.valid;
    source.is_palm = state.palm;
    source.tip_switch.down = tip;
    Native result;
    TypeCover::setNativeContactState(source, result, index, Index, Palm);
    return result;
}
// One report for a persistent transducer, in the order
// VoodooI2CMultitouchHIDEventDriver::handleDigitizerTransducerReport applies it.
static Native report(Source& slot, bool tip, bool confidence) {
    Contact state;
    state.update(Contact::Confidence, confidence, true);
    slot.tip_switch.down = tip;
    slot.is_valid = state.valid;
    slot.is_palm = state.palm;
    Native result;
    TypeCover::setNativeContactState(slot, result, 0, Index, Palm);
    return result;
}
static void classify(Native* t, unsigned count, bool button = false) {
    TypeCover::classifyThumb(t, count, button, Palm, Thumb);
}
int main() {
    Contact normal;
    normal.update(Contact::Confidence, true, true);
    auto t = native(normal, true);
    assert(t.isValid && t.isTransducerActive && t.fingerType == Index);

    // Next report: Confidence 1 -> 0 does not omit an active contact.
    Contact demoted;
    demoted.update(Contact::Confidence, false, true);
    t = native(demoted, true);
    assert(t.isValid && t.isTransducerActive && t.fingerType == Palm);

    // Actual release still reaches VoodooInput, including Confidence=0.
    // Activity remains TipSwitch-based; InRange is not an activity override.
    t = native(normal, false);
    assert(t.isValid && !t.isTransducerActive && t.fingerType == Index);

    // Each report's Confidence determines the palm state, including lift.
    Source slot;
    t = report(slot, true, true);
    assert(t.isTransducerActive && t.fingerType == Index);
    t = report(slot, false, false);
    assert(t.isValid && !t.isTransducerActive && t.fingerType == Palm);
    t = report(slot, true, false);
    t = report(slot, false, true);
    assert(!t.isTransducerActive && t.fingerType == Index);

    // A fresh report with no confidence/validity elements uses normal defaults.
    Contact absent;
    t = native(absent, true, 3);
    assert(t.isValid && t.isTransducerActive && t.fingerType == Little);
    Contact recovered;
    recovered.update(Contact::Confidence, true, true);
    assert(!recovered.palm && recovered.valid);

    // 0x32 is InRange, not Confidence or DataValid: it changes neither policy.
    absent.update(0x32, false, true);
    assert(absent.valid && !absent.palm);

    // Explicit DataValid (0x37) and Quality (0x36) retain validity behavior.
    // Confidence and explicit validity remain independent in either order.
    for (unsigned usage : {unsigned(Contact::DataValid), unsigned(Contact::Quality)}) {
        for (bool confidenceFirst : {false, true}) {
            Contact state;
            if (confidenceFirst)
                state.update(Contact::Confidence, false, true);
            state.update(usage, false, true);
            if (!confidenceFirst)
                state.update(Contact::Confidence, false, true);
            t = native(state, true);
            assert(!t.isValid && t.fingerType == Palm);
            state.update(usage, true, true);
            t = native(state, true);
            assert(t.isValid && t.isTransducerActive && t.fingerType == Palm);
        }
    }
    // Non-finger Confidence keeps its previous validity meaning, never palm.
    for (unsigned usage : {unsigned(Contact::Confidence), unsigned(Contact::DataValid), unsigned(Contact::Quality)}) {
        Contact stylus;
        stylus.update(usage, false, false);
        assert(!stylus.valid && !stylus.palm);
        stylus.update(usage, true, false);
        assert(stylus.valid && !stylus.palm);
    }

    // Unchanged normal 4F thumb choice, including equal/zero Y and last wins.
    Native four[4];
    for (unsigned i = 0; i < 4; ++i)
        four[i] = native(normal, true, i);
    four[2].currentCoordinates.y = 100;
    classify(four, 4);
    assert(four[2].fingerType == Thumb);

    // Exact changed branch: highest-Y palm cannot become a thumb during 4F.
    Native mixed[5];
    for (unsigned i = 0; i < 4; ++i)
        mixed[i] = native(normal, true, i);
    mixed[3].currentCoordinates.y = 80;
    mixed[4] = native(demoted, true, 4);
    mixed[4].currentCoordinates.y = 1000;
    classify(mixed, 5);
    assert(mixed[3].fingerType == Thumb && mixed[4].fingerType == Palm);

    // Three fingers plus a palm are not four eligible fingers.
    mixed[0] = native(demoted, true);
    mixed[3].fingerType = Little;
    classify(mixed, 4);
    assert(mixed[0].fingerType == Palm && mixed[3].fingerType == Little);
    // Button path still nominates the lowest normal finger, never the palm.
    mixed[0].currentCoordinates.y = 1000;
    classify(mixed, 4, true);
    assert(mixed[0].fingerType == Palm && mixed[3].fingerType == Thumb);

    // All-palm and all-invalid click frames must not overwrite slot zero.
    Native palms[2] = {native(demoted, true), native(demoted, true)};
    classify(palms, 2, true);
    assert(palms[0].fingerType == Palm && palms[1].fingerType == Palm);
    Contact invalid;
    invalid.update(Contact::DataValid, false, true);
    Native omitted[2] = {native(invalid, true), native(invalid, true, 1)};
    classify(omitted, 2, true);
    assert(omitted[0].fingerType == Index && omitted[1].fingerType == Middle);
    classify(omitted, 0, true);
    std::puts("PASS: confidence/validity split, native contact/release and palm-safe thumb classification");
}
