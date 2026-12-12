// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include "ContactWire.hpp"

namespace BigSurfContact {

enum class Decision { Accepted, Invalid, Unauthorized, Busy, Stale, NotNeutral, NotReady, Exhausted };
struct OwnershipResult {
    Decision decision = Decision::Accepted;
    uint64_t outputGeneration = 0;
    bool neutralize = false;
    bool ownerChanged = false;
    Reason reason = Reason::None;
};

// Portable control policy, NOT an authentication mechanism or a kernel endpoint.
// Integration MUST serialize transport updates, connection death, session checks,
// command validation AND actual output in one gate. Connection IDs come from the
// kernel, are nonzero and are never reused during this object's lifetime. Tokens
// alone confer no authority. authenticatedActiveSession is a trusted kernel-side
// decision, never a field provided by a client.
//
// neutralize requests cancellation of every held output (including inertia and
// gesture phases) by the controlled sink. Only that sink may acknowledgeNeutral
// after cleanup actually finishes. A helper's acknowledgment is not sufficient.
// Neither fallback nor owner output is permitted while cleanup is outstanding.
// This class deliberately cannot claim that a failed sink released anything.
class Ownership {
public:
    explicit Ownership(uint64_t initialOutputGeneration = 1)
        : outputGeneration_(initialOutputGeneration), exhausted_(!initialOutputGeneration) {}

    uint64_t outputGeneration() const { return outputGeneration_; }
    uint64_t transportGeneration() const { return transport_; }
    uint64_t frameSequence() const { return sequence_; }
    uint64_t ownerConnection() const { return owner_; }
    bool needsNeutralization() const { return needsNeutralization_; }
    bool hardwareNeutral() const { return neutral_; }
    bool fallbackAllowed() const {
        return readyForOutput() && !owner_;
    }

    // Called by transport lifecycle code, not by a user command. Monotonic
    // generations fence queued frames from a previous connection/reset.
    OwnershipResult setTransport(uint64_t generation, bool available) {
        if (exhausted_) return result(Decision::Exhausted);
        if (!generation || generation < transport_) return result(Decision::Invalid);
        if (generation == transport_ && available == available_) return result();
        // Preserve the replay cursor when availability changes within an epoch.
        if (generation != transport_) {
            sequence_ = 0;
            for (unsigned i = 0; i < historyDepth; ++i) frameSequences_[i] = 0;
        }
        transport_ = generation;
        available_ = available;
        return revoke(available ? Reason::TransportChange : Reason::DeviceRemoval, true);
    }

    OwnershipResult observe(const Frame &frame) {
        if (exhausted_) return result(Decision::Exhausted);
        if (!available_) return result(Decision::NotReady);
        if (!valid(frame)) return revoke(Reason::Malformed, true, Decision::Invalid);
        const Header &h = frame.header;
        if (h.transportGeneration != transport_ || h.sequence <= sequence_)
            return result(Decision::Stale);
        if (h.timestampNs < timestamp_) return revoke(Reason::Malformed, true, Decision::Invalid);
        Reason reason = sequence_ && h.sequence - sequence_ != 1 ? Reason::SequenceGap : Reason::None;
        sequence_ = h.sequence;
        timestamp_ = h.timestampNs;
        const unsigned slot = unsigned(sequence_ % historyDepth);
        frameSequences_[slot] = sequence_; frameTimestamps_[slot] = timestamp_;
        if (frame.flags & FrameCancelled) reason = frame.reason;
        bool usableTip = false;
        for (unsigned i = 0; i < frame.count; ++i) {
            const Contact &c = frame.contacts[i];
            if (c.flags & ContactCancelled) reason = c.reason;
            if ((c.flags & Tip) && !(c.flags & (Suppressed | ContactCancelled)) &&
                (!(c.flags & ConfidenceValid) || (c.flags & Confident))) usableTip = true;
        }
        if (reason == Reason::None && !genuineAllUp(frame) && !usableTip)
            reason = frame.flags & SuppressedPresent ? Reason::Suppression : Reason::NeutralUnknown;
        OwnershipResult action = reason == Reason::None ? result() : revoke(reason, true);
        if (exhausted_) return action;
        // An explicit fresh complete all-up snapshot may establish a new neutral
        // boundary after a gap; no motion is interpolated across that gap.
        neutral_ = genuineAllUp(frame) && !penInRange_;
        if (neutral_) blocked_ = false;
        if (penInRange_) blocked_ = true;
        return action;
    }

    OwnershipResult command(uint64_t connection, bool authenticatedActiveSession, const Command &c) {
        if (!connection || !authenticatedActiveSession) return result(Decision::Unauthorized);
        if (exhausted_) return result(Decision::Exhausted);
        if (!valid(c)) return result(Decision::Invalid);
        if (c.outputGeneration != outputGeneration_ || c.header.transportGeneration != transport_)
            return result(Decision::Stale);
        if (c.operation == Operation::Claim) {
            if (c.observedFrameSequence != sequence_ || c.header.timestampNs < timestamp_)
                return result(Decision::Stale);
            if (owner_) return result(Decision::Busy);
            if (!available_ || needsNeutralization_ || penInRange_) return result(Decision::NotReady);
            if (!neutral_ || blocked_) return result(Decision::NotNeutral);
            // First cancel the basic fallback as well: hardware all-up alone is
            // not evidence that its last button-up reached the output sink.
            OwnershipResult action = revoke(Reason::Release, false);
            if (exhausted_) return action;
            owner_ = connection;
            token_ = c.token;
            commandSequence_ = c.header.sequence;
            commandTimestamp_ = c.header.timestampNs;
            outputFrameSequence_ = sequence_;
            action.ownerChanged = true;
            return action;
        }
        if (owner_ != connection || token_ != c.token) return result(Decision::Unauthorized);
        if (c.header.sequence <= commandSequence_ || c.header.timestampNs < commandTimestamp_)
            return result(Decision::Stale);
        // Release is allowed while cleanup is pending; output is not.
        if (c.operation == Operation::Release) return revoke(Reason::Release, false);
        if (!readyForOutput()) return result(Decision::NotReady);
        // A producer can advance while a helper's reply is in flight. Accept
        // ordered replies within the bounded published history, not just replies
        // to the latest frame (which would starve input at high report rates).
        const uint64_t observed = c.observedFrameSequence;
        const unsigned slot = unsigned(observed % historyDepth);
        if (observed < outputFrameSequence_ || observed > sequence_ || sequence_ - observed >= historyDepth ||
            frameSequences_[slot] != observed || c.header.timestampNs < frameTimestamps_[slot])
            return result(Decision::Stale);
        commandSequence_ = c.header.sequence;
        commandTimestamp_ = c.header.timestampNs;
        outputFrameSequence_ = observed;
        return result();
    }

    OwnershipResult disconnected(uint64_t connection) {
        if (!connection || connection != owner_) return result();
        return revoke(Reason::OwnerDeath, false);
    }
    OwnershipResult sessionLost() { return revoke(Reason::SessionLoss, false); }
    OwnershipResult penProximity(bool inRange) {
        if (inRange == penInRange_) return result();
        penInRange_ = inRange;
        // Both edges require a subsequent genuine all-up, not a suppressed empty.
        return revoke(Reason::PenTakeover, true);
    }
    // Queue loss, invalid decode, timeout and capture invalidation come from the
    // trusted producer. They invalidate knowledge of physical neutrality.
    OwnershipResult cancel(Reason reason) {
        if (!validReason(reason) || reason == Reason::None) return result(Decision::Invalid);
        return revoke(reason, true);
    }
    bool acknowledgeNeutral(uint64_t generation) {
        if (generation != outputGeneration_ || exhausted_) return false;
        needsNeutralization_ = false;
        return true;
    }

private:
    bool readyForOutput() const {
        return !exhausted_ && available_ && sequence_ && !penInRange_ &&
            !blocked_ && !needsNeutralization_;
    }
    OwnershipResult result(Decision decision = Decision::Accepted) const {
        OwnershipResult r;
        r.decision = decision; r.outputGeneration = outputGeneration_;
        return r;
    }
    OwnershipResult revoke(Reason reason, bool forgetNeutral,
                           Decision decision = Decision::Accepted) {
        const bool hadOwner = owner_ != 0;
        owner_ = 0; token_ = {}; commandSequence_ = commandTimestamp_ = outputFrameSequence_ = 0;
        if (forgetNeutral) neutral_ = false;
        blocked_ = !neutral_;
        needsNeutralization_ = true;
        // Never wrap and accidentally authorize a historical output command.
        if (exhausted_ || outputGeneration_ == UINT64_MAX) {
            exhausted_ = true; available_ = false; blocked_ = true;
            decision = Decision::Exhausted;
        } else ++outputGeneration_;
        OwnershipResult r = result(decision);
        r.neutralize = true; r.ownerChanged = hadOwner; r.reason = reason;
        return r;
    }
    uint64_t outputGeneration_ = 1, transport_ = 0, sequence_ = 0, timestamp_ = 0;
    uint64_t owner_ = 0, commandSequence_ = 0, commandTimestamp_ = 0, outputFrameSequence_ = 0;
    uint64_t frameSequences_[historyDepth]{}, frameTimestamps_[historyDepth]{};
    SessionToken token_{};
    bool exhausted_ = false, available_ = false, neutral_ = false, blocked_ = true;
    bool needsNeutralization_ = true, penInRange_ = false;
};
} // namespace BigSurfContact
