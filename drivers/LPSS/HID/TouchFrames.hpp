// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include "TouchDescriptor.hpp"
namespace BigSurfTouch {
struct Frame {Contact contacts[maxContacts]{};unsigned count=0;bool hasSuppressedContact=false;};
// Separate type so contact IPC cannot accidentally consume the filtered pointer
// view. Published only with Ready, after ALL hybrid packets have assembled.
struct RawFrame {Contact contacts[maxContacts]{};unsigned count=0;};
enum class Result { Ignored, Pending, Ready, Invalid };
// Linux hid-multitouch.c (MT_CLS_WIN_8, MT_QUIRK_STICKY_FINGERS): contacts not
// re-reported within 100 ms are released by mt_expired_timeout.
constexpr unsigned staleContactMS=100;
// No incomplete frame is published. Count zero continues a hybrid frame only
// while one is pending; otherwise it is an explicit empty frame.
struct Frames {
    Frame pending{},last{};unsigned expected=0,received=0,duplicates=0;uint32_t scan=0;
    // #398 penRangeIgnored: touch reports dropped while the pen is in range that
    // carried a touching record, counted per report (a hybrid frame's packets
    // cannot be told apart while assembly is off, so a sequence count is not kept).
    unsigned penRangeIgnored=0;
    // active: the last complete frame held a tip contact (confident or not), so
    // the device owes another report within staleContactMS.
    bool assembling=false,scanValid=false,penInRange=false,active=false;
    void discard(){pending=Frame{};expected=0;received=0;assembling=false;scanValid=false;}
    void reset(){discard();last=Frame{};penInRange=false;active=false;}
    bool pen(bool range){bool release=range&&!penInRange;penInRange=range;if(range){discard();last=Frame{};active=false;}return release;}
    // The sticky-finger release: true once when a complete frame left contacts
    // down and no report followed. The caller cancels the sequence.
    bool releaseStale(){if(!active||assembling)return false;active=false;last=Frame{};return true;}
    Result accept(const Packet &p,Frame &out,RawFrame *raw=nullptr) {
        if(!p.hasTouch)return Result::Ignored;
        if(penInRange) {
            for(unsigned i=0;i<p.records&&i<maxContacts;i++)if(p.contacts[i].tip){++penRangeIgnored;break;}
            return Result::Ignored;
        }
        if(p.records>maxContacts||p.count>maxContacts){discard();return Result::Invalid;}
        if(p.hasCount&&p.count) {
            // A new count starts a new frame, abandoning any incomplete one.
            discard();expected=p.count;assembling=true;scan=p.scan;scanValid=p.hasScan;
        } else if(!assembling) {
            if(p.hasCount) {
                // A count-zero packet outside a frame is a release-all sentinel only
                // when it carries no touching record. One with a tip is the tail of
                // a frame whose first packet was lost (reset, read failure): it is
                // not an all-up and must not rearm the gesture state.
                for(unsigned i=0;i<p.records;i++)if(p.contacts[i].tip)return Result::Invalid;
                last=Frame{};active=false;out=last;if(raw)*raw=RawFrame{};return Result::Ready;
            }
            expected=p.records;assembling=true;scan=p.scan;scanValid=p.hasScan;
        }
        // Linux drivers/hid/hid-multitouch.c:mt_touch_report allows Scan Time to advance
        // across continuation packets of a multi-packet hybrid frame. Its value is never
        // compared, so a counter wrap inside a frame is harmless; timestamps are host time.
        if(scanValid){if(!p.hasScan){discard();return Result::Invalid;}scan=p.scan;}
        unsigned take=p.records;
        if(take>expected-received)take=expected-received;
        for(unsigned i=0;i<take;i++) {
            ++received;
            const Contact &contact=p.contacts[i];
            // MT_QUIRK_IGNORE_DUPLICATES: a repeated ID in one frame keeps the first
            // record. It still counts toward Contact Count, which counts records sent.
            bool repeated=false;
            for(unsigned j=0;j<pending.count;j++)if(pending.contacts[j].id==contact.id)repeated=true;
            if(repeated){++duplicates;continue;}
            if(contact.tip&&!contact.confidence)pending.hasSuppressedContact=true;
            pending.contacts[pending.count++]=contact;
        }
        if(received!=expected)return Result::Pending;
        if(raw) {
            *raw=RawFrame{};raw->count=pending.count;
            for(unsigned i=0;i<pending.count;i++)raw->contacts[i]=pending.contacts[i];
        }
        Frame complete{};
        complete.hasSuppressedContact=pending.hasSuppressedContact;
        active=false;
        for(unsigned i=0;i<pending.count;i++) {
            if(pending.contacts[i].tip)active=true;
            if(pending.contacts[i].tip&&pending.contacts[i].confidence)complete.contacts[complete.count++]=pending.contacts[i];
        }
        discard();last=complete;out=complete;return Result::Ready;
    }
};
}
