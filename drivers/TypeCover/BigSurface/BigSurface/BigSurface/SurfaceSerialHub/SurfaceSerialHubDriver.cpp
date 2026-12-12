//
//  SurfaceSerialHubDriver.cpp
//  SurfaceSerialHub
//
//  Created by Xavier on 2021/10/29.
//  Copyright © 2021 Xia Shangning. All rights reserved.
//

#include "SurfaceSerialHubDriver.hpp"
#ifndef BIGSURF_TYPECOVER_CANDIDATE
#include "../../../../VoodooSerial/VoodooSerial/ACPIParser/VoodooACPIResourcesParser.hpp"
#endif
#include "SamResources.hpp"
#include "EventUpdate.hpp"
#include "EventActivation.hpp"
#ifndef BIGSURF_TYPECOVER_CANDIDATE
#include "../SurfaceSerialHubDevices/SurfaceBatteryNub.hpp"
#endif
#include "../SurfaceSerialHubDevices/SurfaceHIDNub.hpp"
#include <IOKit/IOUserClient.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <libkern/c++/OSArray.h>

struct SurfaceSerialEventRegistryConfig {
    UInt8 target_category;
    UInt8 target_id;
    UInt8 cid_enable;
    UInt8 cid_disable;
};

static const SurfaceSerialEventRegistryConfig event_conf[] = {
    {SSH_TC_SAM, SSH_TID_PRIMARY, SSH_CID_SAM_ENABLE_EVENT, SSH_CID_SAM_DISABLE_EVENT},
    {SSH_TC_REG, SSH_TID_SECONDARY, SSH_CID_REG_ENABLE_EVENT, SSH_CID_REG_DISABLE_EVENT},
    {SSH_TC_KIP, SSH_TID_SECONDARY, SSH_CID_KIP_ENABLE_EVENT, SSH_CID_KIP_DISABLE_EVENT},
};

OSDefineMetaClassAndAbstractStructors(SurfaceSerialHubClient, IOService);

#define super IOService
OSDefineMetaClassAndStructors(SurfaceSerialHubDriver, IOService);

void err_dump(const char *name, const char *str, UInt8 *buffer, UInt16 len) {
    IOLog("%s::%s\n", name, str);
    if (len == 0)
        return;
    IOLog("%s::msg dump: length: %d\n", name, len);
    int row = (len-1)/16 + 1;
    for (int r=0; r<row; r++) {
        UInt8 line[16] = {0};
        for (int i=0; i < 16 && r*16+i < len; i++) {
            line[i] = buffer[r*16+i];
        }
        IOLog("%s::%02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x \n", name, line[0], line[1], line[2], line[3], line[4], line[5], line[6], line[7], line[8], line[9], line[10], line[11], line[12], line[13], line[14], line[15]);
    }
}

void SurfaceSerialHubDriver::bufferReceived(VoodooUARTController *sender, UInt8 *buffer, UInt16 length) {
    if (!buffer || !length || length > fifo_size || !receive_lock) return;
    IOLockLock(receive_lock);
    int next = SSH_RING_BUFFER_NEXT(last);
    if (!awake || stopping || ring_buffer[next].filled_len) {
        if (awake && !stopping) ++ring_drops;
        IOLockUnlock(receive_lock);
        return;
    }
    memcpy(ring_buffer[next].buffer, buffer, length);
    ring_buffer[next].filled_len = length;
    ring_buffer[next].stamp_ns = uptimeNs();
    last = next;
    IOLockUnlock(receive_lock);
    uart_interrupt->interruptOccurred(nullptr, this, 0);
}

void SurfaceSerialHubDriver::processReceivedBuffer(IOInterruptEventSource *sender, int count) {
    UInt8 copy[64];
    for (;;) {
        uint64_t stamp = 0;
        IOLockLock(receive_lock);
        UInt16 length = ring_buffer[current].filled_len;
        if (length) {
            stamp = ring_buffer[current].stamp_ns;
            memcpy(copy, ring_buffer[current].buffer, length);
            ring_buffer[current].filled_len = 0;
            current = SSH_RING_BUFFER_NEXT(current);
        }
        IOLockUnlock(receive_lock);
        if (!length) break;
        receive_delay.note(stamp, uptimeNs());
        _process(copy, length);
        publishDiagnostics();
    }
}

void SurfaceSerialHubDriver::_process(UInt8 *buffer, UInt16 length) {
    // Linux ssh_ptl_rx_threadfn: append, then evaluate the buffer until a frame
    // needs more bytes. Every frame already buffered is handled now.
    size_t offset = 0;
    while (offset < length) {
        offset += decoder.append(buffer + offset, length - offset);
        for (;;) {
            BigSurfSAM::Decoder::Outcome outcome;
            BigSurfSAM::Decoder::Result result = decoder.evaluate(outcome);
            // Linux ssh_ptl_rx_eval NAKs bytes it skips to reach a SYN: what is
            // left of an invalid frame, or noise between frames.
            if (outcome.skipped) sendNAK();
            if (result == BigSurfSAM::Decoder::More) break;
            if (result == BigSurfSAM::Decoder::Invalid) {
                ++invalid_frames;
                uint64_t now = uptimeNs();
                IOLockLock(receive_lock);
                invalid_frame_log.record(outcome, now, pending_list.inFlight());
                IOLockUnlock(receive_lock);
                continue;
            }
            rx_msg.pos = static_cast<UInt16>(outcome.length);
            memcpy(rx_msg.cache, decoder.bytes, outcome.length);
            decoder.consume(outcome.length);
            processMessage();
            rx_msg.pos = 0;
        }
    }
}

#define ERR_DUMP_MSG(str) err_dump(getName(), str, rx_msg.cache, rx_msg.pos)

IOReturn SurfaceSerialHubDriver::processMessage() {
    if (rx_msg.pos < 10) {
        sendNAK();
        ERR_DUMP_MSG("Message received incomplete! Protential data loss!");
        return kIOReturnError;
    }
    SurfaceSerialMessage *message = reinterpret_cast<SurfaceSerialMessage *>(rx_msg.cache);
    SurfaceSerialCommand *command;
    UInt8 *rx_data;
    UInt16 calc_crc, crc, rx_data_len;
    WaitingRequest *req;
    PendingCommand *cmd;
    bool found = false;
    if (message->syn != SSH_SYN_BYTES) {
        sendNAK();
        ERR_DUMP_MSG("syn btyes error!");
        return kIOReturnError;
    }
    if (message->frame_crc != crc_ccitt_false(CRC_INITIAL, rx_msg.cache+2, sizeof(SurfaceSerialFrame))) {
        sendNAK();
        ERR_DUMP_MSG("frame crc error!");
        return kIOReturnError;
    }
    if (rx_msg.pos != message->frame.length+10) {
        sendNAK();
        ERR_DUMP_MSG("data length error!");
        return kIOReturnError;
    }
    switch (message->frame.type) {
        case SSH_FRAME_TYPE_ACK:
            if (rx_msg.cache[SSH_PAYLOAD_OFFSET]!=0xFF || rx_msg.cache[SSH_PAYLOAD_OFFSET+1]!=0xFF) {
                sendNAK();
                ERR_DUMP_MSG("payload crc for ACK should be 0xFFFF!");
                return kIOReturnError;
            }
            // Linux ssh_ptl_acknowledge: the ACK completes the frame on the
            // wire and frees the window for the next queued frame.
            cmd = pending_list.acknowledged(message->frame.seq_id);
            if (cmd) {
                UInt16 request_id = cmd->request_id;
                destroyCommand(cmd);
                completeACK(request_id, kIOReturnSuccess);
                pumpTransmit();
            } else
                DBG_LOG("Warning, no pending command found for seq_id %d", message->frame.seq_id);
            break;
        case SSH_FRAME_TYPE_NAK:
            LOG("Warning, NAK received! Resending the frame awaiting its ACK!");
            pending_list.nak([](PendingCommand *resend) {
                resend->timer->cancelTimeout();
                resend->timer->setTimeoutUS(1);
            });
            break;
        case SSH_FRAME_TYPE_DATA_SEQ:
        case SSH_FRAME_TYPE_DATA_NSQ:
            // Decoder validates lengths and both CRCs before this method.
            if (message->frame.length < sizeof(SurfaceSerialCommand)) return kIOReturnBadArgument;
            command = reinterpret_cast<SurfaceSerialCommand *>(rx_msg.cache+SSH_PAYLOAD_OFFSET);
            rx_data = command->data;
            rx_data_len = message->frame.length - sizeof(SurfaceSerialCommand);
            calc_crc = crc_ccitt_false(CRC_INITIAL, rx_msg.cache+SSH_PAYLOAD_OFFSET, message->frame.length);
            crc = *(reinterpret_cast<UInt16 *>(rx_data+rx_data_len));
            if (crc != calc_crc) {
                sendNAK();
                ERR_DUMP_MSG("payload crc error!");
                return kIOReturnError;
            }
            // Linux ssh_packet_layer.c:ssh_ptl_rx_eval acknowledges valid
            // sequenced frames and filters retransmissions before ssh_rtl_rx_data
            // inspects command type or target ID.
            if (message->frame.type == SSH_FRAME_TYPE_DATA_SEQ) {
                const uint64_t ack_start = uptimeNs();
                if (sendACK(message->frame.seq_id) != kIOReturnSuccess) ++ack_send_failures;
                ack_send.note(ack_start, uptimeNs());
                if (receive_sequence.duplicate(message->frame.seq_id)) { ++duplicate_frames; return kIOReturnSuccess; }
            }
            if (command->type != SSH_PAYLOAD_TYPE_COMMAND || command->target_id_out != 0)
                return kIOReturnBadArgument;
            if (command->request_id >= SSH_REQID_MIN) { // a message
                qe_foreach_element_safe(req, &waiting_list, entry) {
                    if (!req->ack_only && req->req_id == command->request_id && req->tc == command->target_category &&
                        req->tid == command->target_id_in && req->iid == command->instance_id && req->cid == command->command_id) {
                        found = true;
                        if (!req->completion.complete(transport_generation)) break;
                        if (rx_data_len) {
                            req->data = new UInt8[rx_data_len];
                            req->data_len = rx_data_len;
                            if (req->data) memcpy(req->data, rx_data, rx_data_len);
                        }
                        req->status = rx_data_len && !req->data ? kIOReturnNoMemory : kIOReturnSuccess;
                        command_gate->commandWakeup(&req->waiting);
                        break;
                    }
                }
                if (!found)
                    DBG_LOG("Warning, received data with unknown tc %x, cid %x", command->target_category, command->command_id);
            } else {    // an event
                recordEvent(command, rx_data_len);
                // Linux kip_hub and kip tablet switch notifiers use
                // SSAM_EVENT_MASK_TARGET only: TID 1 (SAM), any instance.
                if (awake_only && command->target_category == SSH_TC_KIP &&
                    command->target_id_in == SSH_TID_PRIMARY) {
                    if (command->command_id == 0x2c && rx_data_len >= 1) {
                        // Linux ssam_hub_update: a disconnect marks the children
                        // hot-removed before the worker runs; a connect waits
                        // the 250 ms connect delay before querying.
                        IOLockLock(receive_lock);
                        cover_epoch.invalidate();
                        kip_connection_notify = true;
                        ++lifecycle_counters.kip_connection_events;
                        if (!rx_data[0]) {
                            ++lifecycle_counters.kip_disconnect_events;
                            hid_hot_removed_hint = true;
                        } else {
                            ++lifecycle_counters.kip_connect_events;
                            if (BigSurfSAM::connectEventMeansMissedDisconnect(hid_nub != nullptr, uptimeNs(), hid_published_ns)) {
                                ++lifecycle_counters.kip_connect_while_published;
                                hid_hot_removed_hint = true;
                            }
                        }
                        IOLockUnlock(receive_lock);
                        if (!rx_data[0] && hid_nub) hid_nub->notifyInputClosed();
                        scheduleLifecycle(rx_data[0] ? 250 : 0);
                        break;
                    }
                    // Linux surface_aggregator_tabletsw.c: SSAM_EVENT_KIP_CID_COVER_STATE (0x1d).
                    if (command->command_id == 0x1d && rx_data_len >= 1) {
                        UInt8 posture = rx_data[0];
                        setProperty("TypeCoverPostureState", posture, 8);
                        setProperty("TypeCoverPosture", BigSurfSAM::coverPostureName(posture));
                        setProperty("TypeCoverTabletMode", BigSurfSAM::coverPostureTabletMode(posture));
                        setProperty("TypeCoverFolded", BigSurfSAM::coverPostureFolded(posture));
                        IOLockLock(receive_lock);
                        ++lifecycle_counters.posture_events;
                        IOLockUnlock(receive_lock);
                        if (posture == static_cast<UInt8>(BigSurfSAM::CoverPosture::Disconnected)) {
                            IOLockLock(receive_lock);
                            cover_epoch.invalidate();
                            ++lifecycle_counters.posture_disconnect_events;
                            hid_hot_removed_hint = true;
                            IOLockUnlock(receive_lock);
                            if (hid_nub) hid_nub->notifyInputClosed();
                            scheduleLifecycle(0);
                        }
                        break;
                    }
                    if (queue_empty(&event_handler_lists[command->request_id]) && queue_empty(&event_handler_lists[0]))
                        break;
                }
                if (!queue_empty(&event_handler_lists[command->request_id]) || !queue_empty(&event_handler_lists[0])) {
                    EventHandler *h;
                    bool handled = false;
                    const uint64_t dispatch_start = uptimeNs();
                    qe_foreach_element(h, &event_handler_lists[0], entry) {
                        if (h->target_iid == 0 || h->target_iid == command->instance_id) {
                            h->client->eventReceived(command->target_category, command->target_id_in, command->instance_id, command->command_id, rx_data, rx_data_len);
                            handled = true;
                        }
                    }
                    qe_foreach_element(h, &event_handler_lists[command->request_id], entry) {
                        if (h->target_iid == 0 || h->target_iid == command->instance_id) {
                            h->client->eventReceived(command->target_category, command->target_id_in, command->instance_id, command->command_id, rx_data, rx_data_len);
                            handled = true;
                        }
                    }
                    const uint64_t dispatch_max = event_dispatch.max_ns;
                    event_dispatch.note(dispatch_start, uptimeNs());
                    if (event_dispatch.max_ns != dispatch_max) event_dispatch_max_tc = command->target_category;
                    if (!handled)
                        DBG_LOG("Warning, registered event unhandled with unknown iid %x (tc %x, cid %x)", command->instance_id, command->target_category, command->command_id);
                } else {
                    // Expected briefly while hot-removed HID children are being
                    // re-created. Headers only: HID payloads carry keystrokes.
                    UInt64 unhandled = ++event_diagnostics.unhandled;
                    if (!(unhandled & (unhandled - 1)))
                        IOLog("%s::Event unregistered: tc %#x tid %#x iid %#x cid %#x rqid %#x len %u (count %llu)\n", getName(),
                              command->target_category, command->target_id_in, command->instance_id, command->command_id,
                              command->request_id, rx_data_len, unhandled);
                }
            }
            break;
        default:
            sendNAK();
            ERR_DUMP_MSG("Unknown message type!");
            return kIOReturnError;
    }
    
    rx_msg.pos = 0;
    rx_msg.len = SSH_MSG_LENGTH_UNKNOWN;
    
    return kIOReturnSuccess;
}

IOReturn SurfaceSerialHubDriver::sendACK(UInt8 seq_id) {
    UInt8 buffer[SSH_PAYLOAD_OFFSET+2];
    SurfaceSerialMessage *msg = reinterpret_cast<SurfaceSerialMessage *>(buffer);
    msg->syn = SSH_SYN_BYTES;
    msg->frame.type = SSH_FRAME_TYPE_ACK;
    msg->frame.length = 0;
    msg->frame.seq_id = seq_id;
    msg->frame_crc = crc_ccitt_false(CRC_INITIAL, buffer+2, sizeof(SurfaceSerialFrame));
    buffer[SSH_PAYLOAD_OFFSET] = 0xFF;
    buffer[SSH_PAYLOAD_OFFSET+1] = 0xFF;
    return uart_controller->transmitData(buffer, SSH_PAYLOAD_OFFSET+2);
}

IOReturn SurfaceSerialHubDriver::sendNAK() {
    UInt8 buffer[SSH_PAYLOAD_OFFSET+2];
    SurfaceSerialMessage *msg = reinterpret_cast<SurfaceSerialMessage *>(buffer);
    msg->syn = SSH_SYN_BYTES;
    msg->frame.type = SSH_FRAME_TYPE_NAK;
    msg->frame.length = 0;
    msg->frame.seq_id = 0;
    msg->frame_crc = crc_ccitt_false(CRC_INITIAL, buffer+2, sizeof(SurfaceSerialFrame));
    buffer[SSH_PAYLOAD_OFFSET] = 0xFF;
    buffer[SSH_PAYLOAD_OFFSET+1] = 0xFF;
    return uart_controller->transmitData(buffer, SSH_PAYLOAD_OFFSET+2);
}

void SurfaceSerialHubDriver::setLifecycleThread(thread_t thread) {
    IOLockLock(receive_lock);
    lifecycle_thread = thread;
    IOLockUnlock(receive_lock);
}

bool SurfaceSerialHubDriver::isLifecycleThread() {
    IOLockLock(receive_lock);
    bool owner = current_thread() == lifecycle_thread;
    IOLockUnlock(receive_lock);
    return owner;
}

IOReturn SurfaceSerialHubDriver::runClientAction(IOCommandGate::Action action, void *arg0, void *arg1) {
    return command_gate ? command_gate->runAction(action, arg0, arg1) : kIOReturnNotReady;
}

IOReturn SurfaceSerialHubDriver::runClientRegistrationAction(IOCommandGate::Action action, void *arg0, void *arg1) {
    if (!command_gate || !work_loop) return kIOReturnNotReady;
    if (work_loop->onThread()) return kIOReturnNotPermitted;
    struct Request { IOCommandGate::Action action; void *a; void *b; } request {action,arg0,arg1};
    return command_gate->runAction([](OSObject *owner,void *argument,void *,void *,void *) -> IOReturn {
        auto self=static_cast<SurfaceSerialHubDriver *>(owner);
        auto r=static_cast<Request *>(argument);
        // Distinct from event_update_busy: the client transaction calls the
        // per-event register/unregister methods while owning this outer lease.
        BigSurfSAM::EventUpdate<IOCommandGate> update(self->command_gate,self->client_update_busy,self->client_update_callers,&self->waiting_list,THREAD_UNINT);
        return r->action(owner,r->a,r->b,nullptr,nullptr);
    },&request);
}

UInt16 SurfaceSerialHubDriver::sendCommand(UInt8 tc, UInt8 tid, UInt8 iid, UInt8 cid, UInt8 *payload, UInt16 payload_len, bool seq) {
    CommandArguments args {tc, tid, iid, cid, payload, payload_len, seq, nullptr, 0, 0};
    if (!command_gate || command_gate->runAction(OSMemberFunctionCast(IOCommandGate::Action, this, &SurfaceSerialHubDriver::submitCommandGated), &args) != kIOReturnSuccess)
        return 0;
    return args.request_id;
}

IOReturn SurfaceSerialHubDriver::submitCommand(UInt8 tc, UInt8 tid, UInt8 iid, UInt8 cid, UInt8 *payload, UInt16 payload_len, bool seq) {
    CommandArguments args {tc, tid, iid, cid, payload, payload_len, seq, nullptr, 0, 0};
    return command_gate ? command_gate->runAction(OSMemberFunctionCast(IOCommandGate::Action, this, &SurfaceSerialHubDriver::submitCommandGated), &args) : kIOReturnNotReady;
}

IOReturn SurfaceSerialHubDriver::submitCommandAndWaitACK(UInt8 tc, UInt8 tid, UInt8 iid, UInt8 cid, UInt8 *payload, UInt16 payload_len) {
    if (!command_gate || !work_loop) return kIOReturnNotReady;
    if (work_loop->onThread() || work_loop->inGate()) return kIOReturnNotPermitted;
    CommandArguments args {tc, tid, iid, cid, payload, payload_len, true, nullptr, 0, 0};
    return command_gate->runAction(OSMemberFunctionCast(IOCommandGate::Action, this, &SurfaceSerialHubDriver::waitACKGated), &args);
}

static BigSurfSAM::RequestStats::Outcome requestOutcome(IOReturn result) {
    if (result == kIOReturnSuccess) return BigSurfSAM::RequestStats::Succeeded;
    if (result == kIOReturnTimeout || result == kIOReturnIOError) return BigSurfSAM::RequestStats::Failed;
    return BigSurfSAM::RequestStats::Other;
}

IOReturn SurfaceSerialHubDriver::waitACKGated(CommandArguments *args) {
    const uint64_t started = uptimeNs();
    IOReturn result = takeRequestSlot();
    if (result != kIOReturnSuccess) { request_stats.note(started, uptimeNs(), requestOutcome(result)); publishDiagnostics(); return result; }
    result = submitCommandGated(args);
    if (result != kIOReturnSuccess) { releaseRequestSlot(); return result; }
    WaitingRequest request {};
    request.completion.begin(transport_generation);
    request.clock.begin(uptimeNs());
    ++ack_waits;
    request.ack_only = true;
    request.req_id = args->request_id;
    request.status = kIOReturnAborted;
    enqueue(&waiting_list, &request.entry);
    // The frame's own timer gives up after SSH_CMD_TRAIL_CNT transmissions and
    // completes this wait; the backstop also covers frames queued ahead of it.
    IOReturn sleep = sleepForRequest(request);
    remqueue(&request.entry);
    command_gate->commandWakeup(&waiting_list);
    result = request.completion.terminal() ? request.status :
        (sleep == THREAD_TIMED_OUT ? kIOReturnTimeout : kIOReturnAborted);
    if (result == kIOReturnSuccess) ++ack_completed;
    else if (result == kIOReturnAborted) ++ack_cancelled;
    else if (result == kIOReturnTimeout && !request.completion.terminal()) ++ack_timeouts;
    cancelPending(args->request_id);
    releaseRequestSlot();
    request_stats.note(started, uptimeNs(), requestOutcome(result));
    publishDiagnostics();
    return result;
}

IOReturn SurfaceSerialHubDriver::sleepForRequest(WaitingRequest &request) {
    const uint64_t response_ns = uint64_t(SSH_RESPONSE_TIMEOUT) * 1000000ULL;
    const uint64_t backstop_ns = uint64_t(SSH_UNACKED_BACKSTOP) * 1000000ULL;
    IOReturn sleep = THREAD_AWAKENED;
    while (!request.completion.terminal()) {
        // The ACK moves the deadline: Linux counts the response timeout from it.
        uint64_t due = request.clock.deadline(response_ns, backstop_ns), now = uptimeNs();
        if (now >= due) { sleep = THREAD_TIMED_OUT; break; }
        AbsoluteTime interval, deadline;
        nanoseconds_to_absolutetime(due - now, &interval);
        clock_absolutetime_interval_to_deadline(interval, &deadline);
        sleep = command_gate->commandSleep(&request.waiting, deadline, THREAD_INTERRUPTIBLE);
        if (sleep != THREAD_AWAKENED && sleep != THREAD_TIMED_OUT) break;
    }
    return sleep;
}

void SurfaceSerialHubDriver::completeACK(UInt16 request_id, IOReturn status) {
    WaitingRequest *request;
    qe_foreach_element(request, &waiting_list, entry) {
        if (request->req_id != request_id) continue;
        if (!request->ack_only && status == kIOReturnSuccess) {
            // The response timeout starts now (Linux ssh_rtl_timeout_start).
            request->clock.ack(uptimeNs());
            command_gate->commandWakeup(&request->waiting);
        } else if (request->completion.complete(transport_generation)) {
            // ACK waiters end here; a response waiter ends on the ACK give-up
            // (Linux ssh_rtl_packet_callback completes the request with it).
            request->status = status;
            command_gate->commandWakeup(&request->waiting);
        }
    }
}

IOReturn SurfaceSerialHubDriver::takeRequestSlot() {
    if (request_slots.take()) return kIOReturnSuccess;
    // Linux ssh_rtl_tx_can_process: the request waits in the queue until one
    // of the pending requests completes.
    ++request_slot_waits;
    ++request_slot_waiters;
    const UInt64 generation = transport_generation;
    AbsoluteTime interval, deadline;
    nanoseconds_to_absolutetime(uint64_t(SSH_UNACKED_BACKSTOP + SSH_RESPONSE_TIMEOUT) * 1000000ULL, &interval);
    clock_absolutetime_interval_to_deadline(interval, &deadline);
    IOReturn result = kIOReturnSuccess;
    for (;;) {
        if (stopping || transport_generation != generation) { result = kIOReturnAborted; break; }
        if (request_slots.take()) break;
        if (command_gate->commandSleep(&request_slots, deadline, THREAD_UNINT) == THREAD_TIMED_OUT) {
            result = request_slots.take() ? kIOReturnSuccess : kIOReturnTimeout;
            break;
        }
    }
    --request_slot_waiters;
    command_gate->commandWakeup(&waiting_list); // shutdown drain
    publishDiagnostics();
    return result;
}

void SurfaceSerialHubDriver::releaseRequestSlot() {
    request_slots.release();
    command_gate->commandWakeup(&request_slots);
}

IOReturn SurfaceSerialHubDriver::submitCommandGated(CommandArguments *args) {
    IOReturn status = kIOReturnNotReady;
    args->request_id = sendCommandInternal(args->tc, args->tid, args->iid, args->cid, args->payload, args->payload_len, args->seq, &status);
    return status;
}

UInt16 SurfaceSerialHubDriver::sendCommandInternal(UInt8 tc, UInt8 tid, UInt8 iid, UInt8 cid, UInt8 *payload, UInt16 payload_len, bool seq, IOReturn *status) {
    if (status) *status = kIOReturnNotReady;
    if ((payload_len && !payload) || payload_len > SSH_MSG_CACHE_SIZE - 18) {
        if (status) *status = kIOReturnBadArgument;
        return 0;
    }
    BigSurfSAM::Admission admission = BigSurfSAM::admitRequest(clients_ready, clients_ready || isLifecycleThread(), awake, stopping);
    if (admission != BigSurfSAM::Admission::Admit) {
        if (admission == BigSurfSAM::Admission::Quiesced) ++refused_quiesced;
        else if (admission == BigSurfSAM::Admission::Asleep) ++refused_asleep;
        else ++refused_stopping;
        publishAdmission();
        return 0;
    }
    // At most one pending command per sequence number; bound allocation too.
    if (pending_list.size() >= 32) { if (status) *status = kIOReturnNoResources; return 0; }
    UInt8 sequence;
    do sequence = static_cast<UInt8>(seq_counter.getID());
    while (pending_list.seqInUse(sequence));
    UInt16 len = sizeof(SurfaceSerialMessage)+sizeof(SurfaceSerialCommand)+payload_len+2;
    UInt8 *buffer = new UInt8[len];
    if (!buffer) { if (status) *status = kIOReturnNoMemory; return 0; }
    
    SurfaceSerialMessage *msg = reinterpret_cast<SurfaceSerialMessage *>(buffer);
    msg->syn = SSH_SYN_BYTES;
    msg->frame.type = seq ? SSH_FRAME_TYPE_DATA_SEQ : SSH_FRAME_TYPE_DATA_NSQ;
    msg->frame.length = payload_len + 8;
    msg->frame.seq_id = sequence;
    msg->frame_crc = crc_ccitt_false(CRC_INITIAL, buffer+2, sizeof(SurfaceSerialFrame));
    
    SurfaceSerialCommand *cmd = reinterpret_cast<SurfaceSerialCommand *>(msg->payload);
    cmd->type = SSH_PAYLOAD_TYPE_COMMAND;
    cmd->target_category = tc;
    cmd->target_id_out = tid;
    cmd->target_id_in = 0x00;
    cmd->instance_id = iid;
    cmd->request_id = req_counter.getID();
    cmd->command_id = cid;
    
    if (payload_len > 0)
        memcpy(cmd->data, payload, payload_len);
    
    *(reinterpret_cast<UInt16 *>(cmd->data+payload_len)) = crc_ccitt_false(CRC_INITIAL, msg->payload, sizeof(SurfaceSerialCommand)+payload_len);
    
    UInt16 request_id = cmd->request_id;
    IOReturn submitted = sendCommandGated(buffer, &len, &seq);
    if (status) *status = submitted;
    if (submitted != kIOReturnSuccess) {
        LOG("Sending command failed!");
        delete[] buffer;
        return 0;
    }
    
    return request_id;
}

IOReturn SurfaceSerialHubDriver::sendCommandGated(UInt8 *tx_buffer, UInt16 *len, bool *seq) {
    PendingCommand *cmd = new PendingCommand;
    if (!cmd) return kIOReturnNoMemory;
    cmd->buffer = tx_buffer;
    cmd->len = *len;
    cmd->sequenced = *seq;
    cmd->seq = reinterpret_cast<SurfaceSerialMessage *>(tx_buffer)->frame.seq_id;
    cmd->request_id = reinterpret_cast<SurfaceSerialCommand *>(tx_buffer + SSH_PAYLOAD_OFFSET)->request_id;
    cmd->timer = IOTimerEventSource::timerEventSource(this, OSMemberFunctionCast(IOTimerEventSource::Action, this, &SurfaceSerialHubDriver::commandTimeout));
    if (!cmd->timer) {
        LOG("Could not create timer for sending command!");
        delete cmd;
        return kIOReturnError;
    }
    if (work_loop->addEventSource(cmd->timer) != kIOReturnSuccess) {
        cmd->timer->release();
        delete cmd;
        return kIOReturnNoResources;
    }
    cmd->timer->enable();
    // Queued in submission order; the window releases it (pumpTransmit).
    pending_list.push(cmd);
    pumpTransmit();
    return kIOReturnSuccess;
}

void SurfaceSerialHubDriver::pumpTransmit() {
    // Transmit from the timer on the work loop, as before the window.
    pending_list.pump([](PendingCommand *cmd) { cmd->timer->setTimeoutUS(1); });
}

void SurfaceSerialHubDriver::destroyCommand(PendingCommand *cmd) {
    pending_list.remove(cmd);
    cmd->timer->cancelTimeout();
    cmd->timer->disable();
    work_loop->removeEventSource(cmd->timer);
    OSSafeReleaseNULL(cmd->timer);
    delete[] cmd->buffer;
    delete cmd;
}

void SurfaceSerialHubDriver::commandTimeout(IOTimerEventSource* timer) {
    PendingCommand *cmd = pending_list.first();
    while (cmd && cmd->timer != timer) cmd = pending_list.next(cmd);
    if (!cmd || !cmd->released) {
        DBG_LOG("Warning, timeout occurred but find no timer");
        return;
    }
    SurfaceSerialCommand *cmd_data = reinterpret_cast<SurfaceSerialCommand *>(cmd->buffer+sizeof(SurfaceSerialMessage));
    UInt16 request_id = cmd->request_id;
    switch (BigSurfSAM::TxQueue<PendingCommand>::fire(cmd)) {
    case BigSurfSAM::TimerAction::TransmitOnce: {
        // Linux ssh_ptl_tx_compl_success: an unsequenced frame is done once sent.
        const uint64_t send_start = uptimeNs();
        const IOReturn sent = uart_controller->transmitData(cmd->buffer, cmd->len);
        frame_send.note(send_start, uptimeNs());
        if (sent != kIOReturnSuccess && (++tx_failures))
            LOG("Sending NSQ command failed for tc %x, tid %x, cid %x, iid %x!", cmd_data->target_category, cmd_data->target_id_out, cmd_data->command_id, cmd_data->instance_id);
        destroyCommand(cmd);
        pumpTransmit();
        break;
    }
    case BigSurfSAM::TimerAction::Transmit: {
        if (cmd->retry.attempts > 1) ++retries;
        const uint64_t send_start = uptimeNs();
        const IOReturn sent = uart_controller->transmitData(cmd->buffer, cmd->len);
        frame_send.note(send_start, uptimeNs());
        if (sent != kIOReturnSuccess && (++tx_failures))
            LOG("Sending SEQ command failed for tc %x, tid %x, cid %x, iid %x!", cmd_data->target_category, cmd_data->target_id_out, cmd_data->command_id, cmd_data->instance_id);
        cmd->timer->setTimeoutMS(SSH_ACK_TIMEOUT);
        break;
    }
    case BigSurfSAM::TimerAction::GiveUp:
        ++ack_timeouts;
        LOG("Receive no ACK for command tc %x, tid %x, cid %x, iid %x!", cmd_data->target_category, cmd_data->target_id_out, cmd_data->command_id, cmd_data->instance_id);
        destroyCommand(cmd);
        // Ends both ACK and response waiters now, not at their deadline.
        completeACK(request_id, kIOReturnTimeout);
        pumpTransmit();
        break;
    }
    publishDiagnostics();
}

IOReturn SurfaceSerialHubDriver::getResponse(UInt8 tc, UInt8 tid, UInt8 iid, UInt8 cid, UInt8 *payload, UInt16 payload_len, bool seq, UInt8 *buffer, UInt16 buffer_len) {
    if ((buffer_len && !buffer) || !command_gate) return kIOReturnBadArgument;
    // commandSleep releases a gate but cannot run this workloop's event
    // callbacks while its own thread is blocked waiting for the response.
    if (!work_loop || work_loop->onThread()) return kIOReturnNotPermitted;
    if (!requestFitsSuspend()) return kIOReturnAborted; // not started; not retryable
    CommandArguments args {tc, tid, iid, cid, payload, payload_len, seq, buffer, buffer_len, 0};
    return command_gate->runAction(OSMemberFunctionCast(IOCommandGate::Action, this, &SurfaceSerialHubDriver::getResponseGated), &args);
}

IOReturn SurfaceSerialHubDriver::getResponseCapacity(UInt8 tc, UInt8 tid, UInt8 iid, UInt8 cid, UInt8 *payload, UInt16 payload_len, bool seq, UInt8 *buffer, UInt16 capacity, UInt16 *actual) {
    if (!actual) return kIOReturnBadArgument;
    *actual = 0;
    if (!buffer || !capacity) return kIOReturnBadArgument;
    if (!command_gate || !work_loop) return kIOReturnNotReady;
    if (work_loop->onThread()) return kIOReturnNotPermitted;
    if (!requestFitsSuspend()) return kIOReturnAborted;
    CommandArguments args {tc, tid, iid, cid, payload, payload_len, seq, buffer, capacity, 0};
    args.exact = false;
    IOReturn result = command_gate->runAction(OSMemberFunctionCast(IOCommandGate::Action, this, &SurfaceSerialHubDriver::getResponseGated), &args);
    if (result == kIOReturnSuccess) *actual = args.response_len;
    return result;
}

bool SurfaceSerialHubDriver::requestFitsSuspend() {
    if (!receive_lock) return true;
    IOLockLock(receive_lock);
    uint64_t deadline = suspend_deadline_ns;
    IOLockUnlock(receive_lock);
    if (!deadline) return true;
    uint64_t now;
    absolutetime_to_nanoseconds(mach_absolute_time(), &now);
    return BigSurfSAM::requestFits(deadline, now, uint64_t(SSH_REQUEST_DEADLINE) * 1000000ULL);
}

void SurfaceSerialHubDriver::publishAdmission() {
    // SAM gate; only on refusals and waits, so steady state publishes nothing.
    setProperty("SAMRequestsRefusedQuiesced", refused_quiesced, 64);
    setProperty("SAMRequestsRefusedAsleep", refused_asleep, 64);
    setProperty("SAMRequestsRefusedStopping", refused_stopping, 64);
    setProperty("SAMRequestAdmissionWaits", admission_waits, 64);
}

void SurfaceSerialHubDriver::copyRequestState(bool &clients, bool &awake_now, bool &stopping_now, bool &suspended) const {
    clients = clients_ready;
    awake_now = awake;
    stopping_now = stopping;
    suspended = lifecycle_suspended;
}

IOReturn SurfaceSerialHubDriver::waitForRequestAdmission(UInt32 timeout_ms) {
    if (!command_gate || !work_loop) return kIOReturnNotReady;
    if (work_loop->onThread()) return kIOReturnNotPermitted;
    struct Wait { SurfaceSerialHubDriver *self; UInt32 ms; } wait {this, timeout_ms};
    return command_gate->runAction([](OSObject *, void *argument, void *, void *, void *) -> IOReturn {
        Wait *w = static_cast<Wait *>(argument);
        SurfaceSerialHubDriver *self = w->self;
        ++self->admission_waits;
        self->publishAdmission();
        AbsoluteTime deadline;
        clock_interval_to_deadline(w->ms, kMillisecondScale, &deadline);
        IOReturn result;
        ++self->admission_waiters;
        for (;;) {
            BigSurfSAM::Admission admission = BigSurfSAM::admitRequest(self->clients_ready, false, self->awake, self->stopping);
            if (admission == BigSurfSAM::Admission::Admit) { result = kIOReturnSuccess; break; }
            if (!BigSurfSAM::waitableAdmission(admission)) { result = kIOReturnNotReady; break; }
            // Woken by restoreLink (clients_ready) or shutdown; else give up at the deadline.
            if (self->command_gate->commandSleep(&self->clients_ready, deadline, THREAD_UNINT) == THREAD_TIMED_OUT) {
                admission = BigSurfSAM::admitRequest(self->clients_ready, false, self->awake, self->stopping);
                result = admission == BigSurfSAM::Admission::Admit ? kIOReturnSuccess : kIOReturnTimeout;
                break;
            }
        }
        --self->admission_waiters;
        self->command_gate->commandWakeup(&self->waiting_list); // shutdown drain
        return result;
    }, &wait);
}

IOReturn SurfaceSerialHubDriver::getResponseGated(CommandArguments *args) {
    const uint64_t started = uptimeNs();
    IOReturn result = takeRequestSlot();
    if (result != kIOReturnSuccess) { request_stats.note(started, uptimeNs(), requestOutcome(result)); publishDiagnostics(); return result; }
    result = submitCommandGated(args);
    if (result != kIOReturnSuccess) { releaseRequestSlot(); return result; }
    // No receive callback can enter this workloop until commandSleep releases
    // the gate; install the waiter before the transmit timer gets to run.
    result = waitResponse(&args->request_id, args->response, &args->response_len, args->exact);
    releaseRequestSlot();
    request_stats.note(started, uptimeNs(), requestOutcome(result));
    publishDiagnostics();
    return result;
}

void SurfaceSerialHubDriver::cancelPending(UInt16 request_id) {
    bool removed = false;
    while (PendingCommand *cmd = pending_list.byRequest(request_id)) {
        destroyCommand(cmd);
        removed = true;
    }
    // A cancelled frame on the wire frees the window (Linux ssh_ptl_cancel).
    if (removed) pumpTransmit();
}

IOReturn SurfaceSerialHubDriver::waitResponse(UInt16 *req_id, UInt8 *buffer, UInt16 *buffer_len, bool exact) {
    WaitingRequest request {};
    request.completion.begin(transport_generation);
    request.clock.begin(uptimeNs());
    if (PendingCommand *pending = pending_list.byRequest(*req_id)) {
        SurfaceSerialCommand *wire = reinterpret_cast<SurfaceSerialCommand *>(pending->buffer + SSH_PAYLOAD_OFFSET);
        request.tc = wire->target_category;
        request.tid = wire->target_id_out;
        request.iid = wire->instance_id;
        request.cid = wire->command_id;
    }
    const UInt64 requestGeneration = transport_generation;
    request.req_id = *req_id;
    request.status = kIOReturnAborted;
    enqueue(&waiting_list, &request.entry);
    IOReturn sleep = sleepForRequest(request);
    remqueue(&request.entry);
    command_gate->commandWakeup(&waiting_list);
    IOReturn result = request.completion.terminal() ? request.status :
        (sleep == THREAD_TIMED_OUT ? kIOReturnTimeout : kIOReturnAborted);
    result = BigSurfSAM::responseStatus(result, kIOReturnSuccess, kIOReturnUnderrun, *buffer_len, request.data_len, exact);
    if (result == kIOReturnSuccess) {
        // Copy only a complete fitting response, preserving fixed-shape users.
        if (request.data_len) memcpy(buffer, request.data, request.data_len);
        *buffer_len = request.data_len;
    }
    if (result == kIOReturnTimeout) {
        ++response_timeouts;
        OSDictionary *last = OSDictionary::withCapacity(8);
        if (last) {
            // ACKed 0: the frame's ACK give-up ended the request.
            const char *keys[] = {"TC", "TID", "IID", "CID", "RequestID", "Generation", "ACKed"};
            const UInt64 values[] = {request.tc, request.tid, request.iid, request.cid, request.req_id, requestGeneration, request.clock.acked};
            for (unsigned i = 0; i < 7; ++i) {
                OSNumber *value = OSNumber::withNumber(values[i], 64);
                if (value) { last->setObject(keys[i], value); value->release(); }
            }
            OSObject *phase = copyProperty("TypeCoverLifecycleStage");
            if (phase) { last->setObject("Phase", phase); phase->release(); }
            setProperty("SAMLastResponseTimeout", last);
            last->release();
        }
    }
    publishDiagnostics();
    delete[] request.data;
    cancelPending(*req_id);
    return result;
}

IOReturn SurfaceSerialHubDriver::registerEvent(SurfaceSerialHubClient *client, SurfaceSerialEventRegistryType type, UInt8 tc, UInt8 iid) {
    // Firmware replies run on this workloop. Callbacks must hand off registry
    // changes to their own worker, just as response queries already require.
    if (work_loop && work_loop->onThread()) return kIOReturnNotPermitted;
    if (static_cast<unsigned>(type) >= SurfaceSerialEventTypeCount || tc >= SSH_REQID_MIN || !command_gate)
        return kIOReturnInvalid;
    return command_gate->runAction(OSMemberFunctionCast(IOCommandGate::Action, this, &SurfaceSerialHubDriver::registerEventGated), client,
        reinterpret_cast<void *>(static_cast<uintptr_t>(type)), reinterpret_cast<void *>(static_cast<uintptr_t>(tc)), reinterpret_cast<void *>(static_cast<uintptr_t>(iid)));
}

IOReturn SurfaceSerialHubDriver::registerEventGated(SurfaceSerialHubClient *client, void *typeArg, void *tcArg, void *iidArg) {
    BigSurfSAM::EventUpdate<IOCommandGate> update(command_gate,event_update_busy,event_update_callers,&waiting_list,THREAD_UNINT);
    SurfaceSerialEventRegistryType type = static_cast<SurfaceSerialEventRegistryType>(reinterpret_cast<uintptr_t>(typeArg));
    UInt8 tc = static_cast<UInt8>(reinterpret_cast<uintptr_t>(tcArg));
    UInt8 iid = static_cast<UInt8>(reinterpret_cast<uintptr_t>(iidArg));
    if (stopping) return kIOReturnNotReady;
    if (client) {
        EventHandler *h;
        if (tc == 0) {  // debug event handler for all events
            if (!queue_empty(&event_handler_lists[0])) {
                LOG("Already has a debug handler!");
                return kIOReturnNoResources;
            }
        } else {
            qe_foreach_element(h, &event_handler_lists[tc], entry) {
                if (h->client == client && h->registry_type == type && (h->target_iid == iid || h->target_iid == 0 || iid == 0)) {
                    LOG("Event already registered!");
                    return kIOReturnAborted;
                }
            }
            
        }
        
        h = new EventHandler;
        if (!h) return kIOReturnNoMemory;
        bool active = false;
        if (tc != 0) {
            // Linux controller.c:ssam_nf_refcount_enable activates a registry /
            // category / instance tuple only for its first consumer.
            EventHandler *other;
            qe_foreach_element(other, &event_handler_lists[tc], entry)
                if (other->registry_type == type && other->target_iid == iid) active = true;
        }
        h->target_iid = iid;
        h->registry_type = type;
        h->client = client;
        return BigSurfSAM::activateEvent<IOReturn>(kIOReturnSuccess,
            [&]() { enqueue(&event_handler_lists[tc], &h->entry); },
            [&]() -> IOReturn {
                if (tc == SSH_TC_BAT) return syncBatteryEvent(type, iid);
                return tc && !active ? sendEventCommand(type,tc,iid,true) : kIOReturnSuccess;
            },
            [&]() { remqueue(&h->entry); delete h; });
    } else {    // client = nullptr means only enabling the event
        if (tc == 0)
            return kIOReturnInvalid;
        if (tc == SSH_TC_BAT) {
            bool previous = battery_event_direct[type][iid];
            battery_event_direct[type][iid] = true;
            IOReturn status = syncBatteryEvent(type, iid);
            if (status != kIOReturnSuccess) battery_event_direct[type][iid] = previous;
            return status;
        }
        return sendEventCommand(type, tc, iid, true);
    }
}

void SurfaceSerialHubDriver::unregisterEvent(SurfaceSerialHubClient *client, SurfaceSerialEventRegistryType type, UInt8 tc, UInt8 iid) {
    if (work_loop && work_loop->onThread()) return;
    if (static_cast<unsigned>(type) >= SurfaceSerialEventTypeCount || tc >= SSH_REQID_MIN || !command_gate) return;
    command_gate->runAction(OSMemberFunctionCast(IOCommandGate::Action, this, &SurfaceSerialHubDriver::unregisterEventGated), client,
        reinterpret_cast<void *>(static_cast<uintptr_t>(type)), reinterpret_cast<void *>(static_cast<uintptr_t>(tc)), reinterpret_cast<void *>(static_cast<uintptr_t>(iid)));
}

IOReturn SurfaceSerialHubDriver::unregisterEventGated(SurfaceSerialHubClient *client, void *typeArg, void *tcArg, void *iidArg) {
    BigSurfSAM::EventUpdate<IOCommandGate> update(command_gate,event_update_busy,event_update_callers,&waiting_list,THREAD_UNINT);
    SurfaceSerialEventRegistryType type = static_cast<SurfaceSerialEventRegistryType>(reinterpret_cast<uintptr_t>(typeArg));
    UInt8 tc = static_cast<UInt8>(reinterpret_cast<uintptr_t>(tcArg));
    UInt8 iid = static_cast<UInt8>(reinterpret_cast<uintptr_t>(iidArg));
    if (client) {
        EventHandler *h;
        qe_foreach_element_safe(h, &event_handler_lists[tc], entry) {
            if (h->client == client && h->registry_type == type && (h->target_iid == iid || iid == 0)) {
                const UInt8 registeredIID = h->target_iid;
                remqueue(&h->entry);
                delete h;
                bool active = false;
                EventHandler *other;
                qe_foreach_element(other, &event_handler_lists[tc], entry)
                    if (other->registry_type == type && other->target_iid == registeredIID) active = true;
                if (tc == SSH_TC_BAT && !stopping) syncBatteryEvent(type, registeredIID);
                // Linux surface_hid_stop: no disable request for a hot-removed
                // device. It would only time out (or race a reattach), and the
                // re-created child enables the same tuple again.
                else if (tc != 0 && !stopping && !(tc == SSH_TC_HID && hid_events_hot_removed) && !active)
                    sendEventCommand(type, tc, registeredIID, false);
                break;
            }
        }
    } else if (tc != 0 && !stopping) {
        if (tc == SSH_TC_BAT) {
            battery_event_direct[type][iid] = false;
            syncBatteryEvent(type, iid);
        } else sendEventCommand(type, tc, iid, false);
    }
    return kIOReturnSuccess;
}

IOReturn SurfaceSerialHubDriver::sendEventCommand(SurfaceSerialEventRegistryType type, UInt8 tc, UInt8 iid, bool enable) {
    SurfaceSerialEventData payload;
    payload.target_category = tc;
    payload.instance_id = iid;
    payload.request_id = tc;
    payload.flags = SSH_EVENT_FLAG_SEQUENCED;
    
    UInt8 ret;
    UInt8 cid = enable ? event_conf[type].cid_enable : event_conf[type].cid_disable;
    if (getResponse(event_conf[type].target_category, event_conf[type].target_id, 0, cid, reinterpret_cast<UInt8 *>(&payload), sizeof(SurfaceSerialEventData), true, &ret, 1) != kIOReturnSuccess || ret != 0) {
        LOG("Unexpected response from event-%sable request", enable ? "en" : "dis");
        return kIOReturnError;
    }
    return kIOReturnSuccess;
}

bool SurfaceSerialHubDriver::init(OSDictionary *properties) {
    if (!super::init(properties))
        return false;
    
    memset(ring_buffer, 0, sizeof(ring_buffer));
    memset(rx_msg.cache, 0, SSH_MSG_CACHE_SIZE);
    rx_msg.pos = 0;
    rx_msg.len = SSH_MSG_LENGTH_UNKNOWN;
    rx_msg.partial_syn = false;
    
    queue_head_init(waiting_list);
    for (int i=0; i < SSH_REQID_MIN; i++)
        queue_head_init(event_handler_lists[i]);
    
    return true;
}

IOReturn SurfaceSerialHubDriver::evaluateSAMDSM(UInt32 function, OSObject **result) {
    // d5e383e1-d892-4a76-89fc-f6aaae7ed5b5, ACPI mixed-endian UUID.
    static const UInt8 guid[] = {0xe1,0x83,0xe3,0xd5,0x92,0xd8,0x76,0x4a,0x89,0xfc,0xf6,0xaa,0xae,0x7e,0xd5,0xb5};
    OSObject *arguments[] = {OSData::withBytes(guid, sizeof(guid)), OSNumber::withNumber(0ULL, 32),
                            OSNumber::withNumber(function, 32), OSArray::withCapacity(1)};
    bool allocated = true;
    for (auto argument : arguments) if (!argument) allocated = false;
    IOReturn status = allocated ? acpi_device->evaluateObject("_DSM", result, arguments, 4) : kIOReturnNoMemory;
    for (auto argument : arguments) if (argument) argument->release();
    return status;
}

IOReturn SurfaceSerialHubDriver::loadSAMCapabilities() {
    using BigSurfSAM::CapabilityStatus;
    IOReturn method = acpi_device->validateObject("_DSM");
    BigSurfSAM::DSMMethod presence = method == kIOReturnSuccess ? BigSurfSAM::DSMMethod::Present :
        (method == kIOReturnNotFound ? BigSurfSAM::DSMMethod::Absent : BigSurfSAM::DSMMethod::Error);
    CapabilityStatus result = BigSurfSAM::loadD0Capability(presence, d0_notifications_supported,
        [&](uint64_t &mask) {
            OSObject *object = nullptr;
            IOReturn status = evaluateSAMDSM(0, &object);
            OSData *data = OSDynamicCast(OSData, object);
            CapabilityStatus decoded = status != kIOReturnSuccess ? CapabilityStatus::EvaluationFailed :
                (data ? CapabilityStatus::Success : CapabilityStatus::InvalidType);
            if (decoded == CapabilityStatus::Success)
                mask = BigSurfSAM::dsmFunctionMask(static_cast<const UInt8 *>(data->getBytesNoCopy()), data->getLength());
            OSSafeReleaseNULL(object);
            return decoded;
        }, [&](uint64_t &value) {
            OSObject *object = nullptr;
            IOReturn status = evaluateSAMDSM(8, &object);
            OSNumber *number = OSDynamicCast(OSNumber, object);
            CapabilityStatus decoded = status != kIOReturnSuccess ? CapabilityStatus::EvaluationFailed :
                (number ? CapabilityStatus::Success : CapabilityStatus::InvalidType);
            if (decoded == CapabilityStatus::Success) value = number->unsigned64BitValue();
            OSSafeReleaseNULL(object);
            return decoded;
        });
    setProperty("TypeCoverD0CapabilityStatus", static_cast<UInt32>(result), 32);
    setProperty("TypeCoverD0NotificationsSupported", d0_notifications_supported);
    return result == CapabilityStatus::Success ? kIOReturnSuccess : kIOReturnError;
}

IOService* SurfaceSerialHubDriver::probe(IOService *provider, SInt32 *score) {
    if (!super::probe(provider, score))
        return nullptr;
    
    acpi_device = OSDynamicCast(IOACPIPlatformDevice, provider);
    if (!acpi_device)
        return nullptr;
    
    if (getDeviceResources() != kIOReturnSuccess) {
        LOG("Could not parse ACPI resources!");
        return nullptr;
    }
    
    awake_only = getProperty("BigSurfAwakeOnly") == kOSBooleanTrue;
#ifdef BIGSURF_TYPECOVER_CANDIDATE
    if (!awake_only) return nullptr;
#endif
    if (!awake_only) gpio_controller = getGPIOController();
    if (!awake_only && !gpio_controller) {
        LOG("Could not find GPIO controller, exiting");
        return nullptr;
    }
#ifndef BIGSURF_TYPECOVER_CANDIDATE
    uart_controller = getUARTController();
    if (!uart_controller) {
        LOG("Could not find UART controller, exiting");
        return nullptr;
    }
    OSString *source = OSDynamicCast(OSString, uart_controller->getProperty("BigSurfACPIResourceSource"));
    if (awake_only && (uart_controller->getProperty("BigSurfAwakeOnly") != kOSBooleanTrue ||
        !source || !source->isEqualTo("\\_SB.PC00.UA00"))) {
        LOG("Awake-only SAM requires the verified Lunar Lake UART candidate");
        return nullptr;
    }
#endif
    receive_lock = IOLockAlloc();
    if (!receive_lock) return nullptr;
    
    // Allocate a ring buffer with size SSH_BUFFER_SIZE to store buffer from UART
    for (int i=0; i < SSH_RING_BUFFER_SIZE; i++)
        ring_buffer[i].buffer = new UInt8[fifo_size];
    
    LOG("Surface Serial Hub found!");
    return this;
}

bool SurfaceSerialHubDriver::start(IOService *provider) {
    setProperty("TypeCoverFeatureDiagnosticsVersion", 3, 32);
    UInt32 version;
    UInt8 ret;
    bool inheritedRecovery = false;
    if (!super::start(provider))
        return false;
    // Publish the initial zero values before connecting UART or accepting data.
    publishDiagnostics();
#ifdef BIGSURF_TYPECOVER_CANDIDATE
    // IOService::startCandidate checks IOResourceMatch after probe and before
    // start. The personality waits for this verified UART's registration, so
    // startup does not depend on which ACPI/PCI matching thread runs first.
    uart_controller = getUARTController();
    if (!uart_controller) {
        LOG("Could not find UART controller, exiting");
        provider->setProperty("TypeCoverSAMStartFailure", "UART readiness lookup");
        return false;
    }
    OSString *source = OSDynamicCast(OSString, uart_controller->getProperty("BigSurfACPIResourceSource"));
    if (awake_only && (uart_controller->getProperty("BigSurfAwakeOnly") != kOSBooleanTrue ||
        !source || !source->isEqualTo("\\_SB.PC00.UA00"))) {
        LOG("Awake-only SAM requires the verified Lunar Lake UART candidate");
        provider->setProperty("TypeCoverSAMStartFailure", "UART readiness lookup");
        return false;
    }
    setProperty("TypeCoverUARTReadinessVersion", 1, 32);
#endif
    setProperty("BigSurfStandbyUARTID", uart_controller->getRegistryEntryID(), 64);
    // A replaced hub can start while its predecessor still owes the EC an
    // exit. Wait off the UART workloop until the coordinator releases UA00.
    if (OSObject *previous = provider->copyProperty("BigSurfStandbySAMOwner")) {
        if (auto fence = OSDynamicCast(IOConditionLock, previous)) {
            fence->lockWhen(1);
            fence->unlock();
        }
        previous->release();
    }
    if (loadSAMCapabilities() != kIOReturnSuccess) {
        provider->setProperty("TypeCoverSAMStartFailure", "SAM DSM capability evaluation");
        return false; // Do not silently treat a malformed supported DSM as absent.
    }

    work_loop = IOWorkLoop::workLoop();
    if (!work_loop) {
        LOG("Could not get work loop");
        goto exit;
    }
    
    command_gate = IOCommandGate::commandGate(this);
    if (!command_gate) {
        LOG("Could not open command gate");
        goto exit;
    }
    work_loop->addEventSource(command_gate);
    
    uart_interrupt = IOInterruptEventSource::interruptEventSource(this, OSMemberFunctionCast(IOInterruptEventAction, this, &SurfaceSerialHubDriver::processReceivedBuffer));
    if (!uart_interrupt) {
        LOG("Could not create uart interrupt!");
        goto exit;
    }
    work_loop->addEventSource(uart_interrupt);
    uart_interrupt->enable();
    if (!awake_only) {
    gpio_interrupt = IOInterruptEventSource::interruptEventSource(this, OSMemberFunctionCast(IOInterruptEventAction, this, &SurfaceSerialHubDriver::gpioWakeUp), this, 0);
    if (!gpio_interrupt) {
        LOG("Could not create gpio interrupt!");
        goto exit;
    }
    work_loop->addEventSource(gpio_interrupt);
    gpio_interrupt->enable();
    }
    if (uart_controller->requestConnect(this, OSMemberFunctionCast(VoodooUARTController::MessageHandler, this, &SurfaceSerialHubDriver::bufferReceived), baudrate, data_bits, stop_bits, parity, flow_control) != kIOReturnSuccess) {
        LOG("Failed to connect to UART controller!");
        goto exit;
    }
    
    uart_connected = true;
    // The ACPI SSH nub outlives the driver. Pair a predecessor's possibly
    // acknowledged D0-exit before VERSION, which a quiet EC may ignore.
    if (provider->getProperty("BigSurfStandbyECRecovery") == kOSBooleanTrue) {
        if (notifySAM(SSH_CID_SAM_D0_ENTRY, ret) != kIOReturnSuccess ||
            notifySAM(SSH_CID_SAM_DISPLAY_ON, ret) != kIOReturnSuccess) goto exit_connected;
        provider->removeProperty("BigSurfStandbyECRecovery");
        inheritedRecovery = true;
    }
    if (getResponse(SSH_TC_SAM, SSH_TID_PRIMARY, 0, SSH_CID_SAM_VERSION, nullptr, 0, true, reinterpret_cast<UInt8 *>(&version), 4) != kIOReturnSuccess) {
        LOG("Failed to get SAM version! UART probably misconfigured!");
        goto exit_connected;
    }
    LOG("SAM version %u.%u.%u", (version >> 24) & 0xff, (version >> 8) & 0xffff, version & 0xff);
    
    if (!inheritedRecovery) {
        if (notifySAM(SSH_CID_SAM_D0_ENTRY, ret) != kIOReturnSuccess)
            DBG_LOG("Unexpected response from D0-entry notification, ret=%x", ret);
        if (notifySAM(SSH_CID_SAM_DISPLAY_ON, ret) != kIOReturnSuccess)
            DBG_LOG("Unexpected response from display-on notification, ret=%x", ret);
    }

    PMinit();
    uart_controller->joinPMtree(this);
    registerPowerDriver(this, myIOPMPowerStates, kIOPMNumberPowerStates);
    
    if (awake_only) {
        lifecycle_lock = IOLockAlloc();
        lifecycle_call = thread_call_allocate(&SurfaceSerialHubDriver::lifecycleCall, this);
        power_call = thread_call_allocate(&SurfaceSerialHubDriver::powerCall, this);
        if (!lifecycle_lock || !lifecycle_call || !power_call) { PMstop(); goto exit_connected; }
        // Hold state 1 ourselves. The registration and add-child clamps are
        // one-shot: with only children holding it, xnu dropped the hub to 0 at
        // boot when the HID start watchdog removed the only child (kit
        // upload-107, no system sleep). Now only the UART domain (sleep) drops it.
        changePowerStateTo(1);
        // 2: hot-removed KIP children are terminated and re-created (re-probe).
        setProperty("TypeCoverLifecycleVersion", 2, 32);
        setProperty("TypeCoverLifecycleDiagnosticsVersion", 1, 32);
        setProperty("TypeCoverSystemWakeQualified", false);
        setProperty("TypeCoverWakeResourceSource", "\\_SB.GPI5");
        setProperty("TypeCoverWakePin", 40, 32);
        // Firmware registry SAM (not the secondary KIP command registry).
        IOLockLock(lifecycle_lock);
        if (sendEventCommand(SurfaceSerialEventHostManagedV1, SSH_TC_KIP, 0, true) != kIOReturnSuccess) {
            IOLockUnlock(lifecycle_lock);
            PMstop(); goto exit_connected;
        }
        updateCover(); // An unplugged cover is a valid initial state.
        // Linux ssam_hub_probe queries once; later passes follow KIP events,
        // resume, and work this pass could not finish.
        unsigned follow_up = lifecycleFollowUpMs(true);
        IOLockUnlock(lifecycle_lock);
        if (follow_up) scheduleLifecycle(follow_up);
    }
    // IOService::start runs on the matching caller, not the SAM workloop.
    // Descriptor queries sleep for RX/TX events, so never initialize nubs from
    // a timer/event callback on the workloop that must deliver those events.
    if (!awake_only && !publishNubs()) {
        LOG("Type Cover descriptor initialization failed; SAM input candidate not published");
        PMstop();
        goto exit_connected;
    }
    registerService();
    return true;
    
exit_connected:
    uart_controller->requestDisconnect(this);
    uart_connected = false;
exit:
    if (command_gate) command_gate->runAction(OSMemberFunctionCast(IOCommandGate::Action, this, &SurfaceSerialHubDriver::shutdownGated));
    releaseResources();
    return false;
}

void SurfaceSerialHubDriver::stop(IOService *provider) {
    IOLockLock(receive_lock);
    lifecycle_stopping = true;
    IOLockUnlock(receive_lock);
    if (power_call) thread_call_cancel_wait(power_call);
    if (power_pending) { power_pending = false; acknowledgeSetPowerState(); }
    if (lifecycle_call) thread_call_cancel_wait(lifecycle_call);
    if (lifecycle_lock) IOLockLock(lifecycle_lock);
    setLifecycleThread(current_thread());
    runClientAction([](OSObject *, void *argument, void *, void *, void *) -> IOReturn {
        SurfaceSerialHubDriver *self = static_cast<SurfaceSerialHubDriver *>(argument);
        self->clients_ready = false;
        return self->flushCacheGated();
    }, this);
    messageClients(kBigSurfSAMMessageQuiesce);
    messageClients(kBigSurfSAMMessageDisarmWake);
    resume_recovery.requestPower(false);
    removeHIDNub();
    UInt8 ret;
    if (!awake_only) {
        getResponse(SSH_TC_SAM, SSH_TID_PRIMARY, 0, SSH_CID_SAM_DISPLAY_OFF, nullptr, 0, true, &ret, 1);
        notifySAM(SSH_CID_SAM_D0_EXIT, ret);
    }
    if (uart_connected) {
        uart_controller->requestDisconnect(this);
        uart_connected = false;
    }
    if (command_gate) command_gate->runAction(OSMemberFunctionCast(IOCommandGate::Action, this, &SurfaceSerialHubDriver::shutdownGated));
    PMstop();
    setLifecycleThread(nullptr);
    releaseResources();
    if (lifecycle_lock) IOLockUnlock(lifecycle_lock);
    super::stop(provider);
}

void SurfaceSerialHubDriver::free() {
    if (lifecycle_lock) { IOLockFree(lifecycle_lock); lifecycle_lock = nullptr; }
    if (receive_lock) { IOLockFree(receive_lock); receive_lock = nullptr; }
    for (int i = 0; i < SSH_RING_BUFFER_SIZE; ++i) {
        delete[] ring_buffer[i].buffer;
        ring_buffer[i].buffer = nullptr;
    }
#ifdef BIGSURF_TYPECOVER_CANDIDATE
    OSSafeReleaseNULL(uart_controller);
#endif
    super::free();
}

IOReturn SurfaceSerialHubDriver::shutdownGated() {
    IOLockLock(receive_lock);
    stopping = true;
    awake = false;
    IOLockUnlock(receive_lock);
    if (hid_nub) hid_nub->notifyInputClosed();
    flushCacheGated();
    command_gate->commandWakeup(&clients_ready); // admission waiters see stopping
    // Each waiter wakes with Aborted and removes its own stack entry before
    // the gate/workloop may be destroyed. No future submission passes stopping.
    while (!queue_empty(&waiting_list) || event_update_callers || client_update_callers || admission_waiters || request_slot_waiters)
        command_gate->commandSleep(&waiting_list, THREAD_UNINT);
    return kIOReturnSuccess;
}

IOReturn SurfaceSerialHubDriver::flushCacheGated() {
    ++transport_generation;
    // Waiters own their stack records; wake them, never delete them here.
    WaitingRequest *request;
    qe_foreach_element(request, &waiting_list, entry) {
        if (request->completion.cancel()) request->status = kIOReturnAborted;
        command_gate->commandWakeup(&request->waiting);
    }
    if (!pending_list.empty()) {
        DBG_LOG("There are still pending commands!");
        while (PendingCommand *cmd = pending_list.first()) destroyCommand(cmd);
    }
    command_gate->commandWakeup(&request_slots); // queued requests see the flush
    IOLockLock(receive_lock);
    if (ring_buffer[current].filled_len) {
        DBG_LOG("There are still raw data unprocessed!");
        while (ring_buffer[current].filled_len) {
            ring_buffer[current].filled_len = 0;
            current = (current + 1) % SSH_RING_BUFFER_SIZE;
        }
    }
    IOLockUnlock(receive_lock);
    decoder.reset();
    receive_sequence.reset();
    rx_msg.pos = 0;
    rx_msg.len = SSH_MSG_LENGTH_UNKNOWN;
    rx_msg.partial_syn = false;
    return kIOReturnSuccess;
}

IOReturn SurfaceSerialHubDriver::setDevicePowerLocked(unsigned long whichState, bool defer_children, bool intervalEdge) {
    if (!intervalEdge && !lifecycleStopping()) {
        bool parentResumed = standbyHeld && standbyFence->getCondition() == 1;
        if (resume_recovery.deferNativePower(whichState != 0, standbyHeld, parentResumed))
            return whichState ? kIOReturnNotReady : suspend_preparation_status;
        if (standbyHeld) releaseStandbyHold();
        whichState = resume_recovery.requestedOn() ? 1 : 0;
    }
    setLifecycleThread(current_thread());
    if (!lifecycleStopping() && whichState == 0 && !lifecycle_suspended) {
        lifecycle_suspended = true;
        runClientAction([](OSObject *, void *argument, void *, void *, void *) -> IOReturn {
            SurfaceSerialHubDriver *self = static_cast<SurfaceSerialHubDriver *>(argument);
            self->clients_ready = false;
            return self->flushCacheGated();
        }, this);
        messageClients(kBigSurfSAMMessageQuiesce);
        setProperty("TypeCoverResumeLinkReady", false);
        runSuspendProtocol(true, intervalEdge);
        // Native PM cannot veto parent-off. Display standby keeps the UART
        // connected so a failed notification can be paired during unwind.
        // Closing input releases held keys/contacts immediately. Keep the PM
        // child attached until the parent transition has been acknowledged;
        // synchronous termination here can wait for this same PM transition.
        if (hid_nub) hid_nub->notifyInputClosed();
        hid_input_open = false;
        setProperty("TypeCoverHIDInputOpen", false);
        IOLockLock(receive_lock);
        awake = false;
        cover_epoch.invalidate();
        IOLockUnlock(receive_lock);
        // ssam_controller_suspend closes request admission but retains the
        // serdev connection. UART drains the final ACK before clock gating.
        if (!intervalEdge) {
            lifecycleStage("uart-disconnect-begin");
            if (uart_connected) uart_controller->requestDisconnect(this);
            uart_connected = false;
            lifecycleStage("uart-disconnect-complete");
        }
        lifecycleStage("sam-cacheflush-begin");
        command_gate->runAction(OSMemberFunctionCast(IOCommandGate::Action, this, &SurfaceSerialHubDriver::flushCacheGated));
        lifecycleStage("sam-cacheflush-complete");
        setProperty("TypeCoverDeviceSuspended", true);
    } else if (!lifecycleStopping() && whichState == 0 &&
               BigSurfSAM::lateSuspendProtocol(lifecycle_suspended, ec_off_notified, !skip_display_off || !skip_d0_exit)) {
        // A quiet off left the EC uninformed; now the UART domain (system sleep)
        // or the GPIO controller is going down. The UART is still in D0 here:
        // PM powers children down before their parent. Reconnect it, notify the
        // EC and arm wake, then close it again. A UART that is not in D0 (a
        // debug local off) cannot carry the notifications, and wake is then
        // not armed: arming is only allowed after display-off and D0-exit.
        late_suspend_ran = true;
        lifecycleStage("sam-late-suspend-begin");
        command_gate->runAction(OSMemberFunctionCast(IOCommandGate::Action, this, &SurfaceSerialHubDriver::flushCacheGated));
        bool link = uartAwake();
        if (link) {
            IOLockLock(receive_lock);
            awake = true;
            IOLockUnlock(receive_lock);
            uart_connected = uart_controller->requestConnect(this,
                OSMemberFunctionCast(VoodooUARTController::MessageHandler, this, &SurfaceSerialHubDriver::bufferReceived),
                baudrate, data_bits, stop_bits, parity, flow_control) == kIOReturnSuccess;
            link = uart_connected;
        }
        runSuspendProtocol(link);
        IOLockLock(receive_lock);
        awake = false;
        cover_epoch.invalidate();
        IOLockUnlock(receive_lock);
        if (uart_connected) uart_controller->requestDisconnect(this);
        uart_connected = false;
        command_gate->runAction(OSMemberFunctionCast(IOCommandGate::Action, this, &SurfaceSerialHubDriver::flushCacheGated));
        lifecycleStage(suspend_preparation_status == kIOReturnSuccess ? "sam-late-suspend-complete" : "sam-late-suspend-failed");
    } else if (!lifecycleStopping() && whichState != 0 && lifecycle_suspended) {
        // Parent UART has resumed before the child's PM notification.
        recoverCover(defer_children);
    }
    setLifecycleThread(nullptr);
    bool retry = !lifecycleStopping() && resume_recovery.requestedOn();
    unsigned retry_delay = lifecycle_suspended ? resume_recovery.retryDelayMs() : 1000;
    if (retry) scheduleLifecycle(retry_delay);
    if (lifecycleStopping()) return kIOReturnNotReady;
    return whichState == 0 ? suspend_preparation_status : (lifecycle_suspended ? kIOReturnNotReady : kIOReturnSuccess);
}

void SurfaceSerialHubDriver::systemWillShutdown(IOOptionBits specifier) {
    // #635 stage A: Linux ssam_serial_hub_shutdown tells the EC the host left
    // D0 on every power-off and restart; without it the EC (and the Flex on its
    // own battery) kept the previous session's state into the next boot. Under
    // lifecycle_lock no pass re-enables events meanwhile; the suspend deadline
    // refuses any request whose worst case would end after the budget.
    const bool halt = specifier == kIOMessageSystemWillPowerOff || specifier == kIOMessageSystemWillRestart;
    if (halt && awake_only && lifecycle_lock && receive_lock) {
        IOLockLock(lifecycle_lock);
        setLifecycleThread(current_thread());
        IOLockLock(receive_lock);
        const bool link = uart_connected && awake && !lifecycle_stopping && !lifecycle_suspended;
        if (link) {
            uint64_t now;
            absolutetime_to_nanoseconds(mach_absolute_time(), &now);
            suspend_deadline_ns = now + uint64_t(BigSurfSAM::kShutdownProtocolBudgetMs) * 1000000ULL;
        }
        IOLockUnlock(receive_lock);
        if (link) {
            UInt8 status = 0;
            auto sequence = BigSurfSAM::runShutdownSequence<IOReturn>(
                [&]() { return disableEventRegistrations(); },
                [&]() { return notifySAM(SSH_CID_SAM_DISPLAY_OFF, status); },
                [&]() { return notifySAM(SSH_CID_SAM_D0_EXIT, status); });
            // Not readable after the reboot: the UART is gone and the message
            // buffer does not survive; a serial or debug console shows it.
            IOLog("TypeCoverSAM: shutdown sequence (%s): events %#x display-off %#x d0-exit %#x\n",
                  specifier == kIOMessageSystemWillRestart ? "restart" : "power-off",
                  sequence.events, sequence.display, sequence.d0);
        }
        setLifecycleThread(nullptr);
        IOLockUnlock(lifecycle_lock);
    }
    super::systemWillShutdown(specifier);
}

void SurfaceSerialHubDriver::runSuspendProtocol(bool link, bool vetoable) {
    // Native PM must finish parent-off. Display standby can abort while the
    // UART is open if an EC notification fails.
    UInt8 status = 0;
    bool sentDisplay = false, sentD0 = false;
    auto preparation = BigSurfSAM::prepareSuspend<IOReturn>(kIOReturnSuccess,
        [&]() { return !link ? kIOReturnNotResponding : hibernate_entry ? disableEventRegistrations() : suppressBatteryEvents(); },
        [&]() { sentDisplay = link && !skip_display_off; return skip_display_off ? kIOReturnSuccess : link ? notifySAM(SSH_CID_SAM_DISPLAY_OFF, status) : kIOReturnNotResponding; },
        [&]() { sentD0 = link && !skip_d0_exit && d0_notifications_supported; return skip_d0_exit ? kIOReturnSuccess : link ? notifySAM(SSH_CID_SAM_D0_EXIT, status) : kIOReturnNotResponding; },
        [&](bool allowed) {
            BigSurfSAMWakeArmRequest request;
            request.allowArm = allowed && !skip_wake_arm && !hibernate_entry;
            messageClients(kBigSurfSAMMessageArmWake, &request);
            return BigSurfSAM::WakeArmResult<IOReturn> {request.requested, request.status};
        }, vetoable);
    // A vetoed phase has no EC reply. Keep its status distinct from a
    // successful notification in the registry readout.
    if (vetoable && preparation.battery != kIOReturnSuccess) preparation.display = kIOReturnNotReady;
    if (vetoable && preparation.display != kIOReturnSuccess) preparation.d0 = kIOReturnNotReady;
    suspend_preparation_status = preparation.result(kIOReturnSuccess);
    // Sent counts, acknowledged or not: a lost ACK must not hide an executed
    // D0-exit from the restore order (the status below is diagnostic only).
    d0_exit_sent = sentD0;
    ec_off_notified = sentDisplay || sentD0;
    setProperty("TypeCoverSuspendECNotified", ec_off_notified);
    setProperty("TypeCoverSuspendBatteryStatus", static_cast<UInt32>(preparation.battery), 32);
    setProperty("TypeCoverSuspendDisplayStatus", static_cast<UInt32>(preparation.display), 32);
    setProperty("TypeCoverSuspendD0ExitStatus", static_cast<UInt32>(preparation.d0), 32);
    setProperty("TypeCoverSuspendProtocolReady", preparation.display == kIOReturnSuccess && preparation.d0 == kIOReturnSuccess);
    setProperty("TypeCoverSuspendWakeRequested", preparation.wake.requested);
    setProperty("TypeCoverSuspendWakeArmStatus", static_cast<UInt32>(preparation.wake.status), 32);
    setProperty("TypeCoverSuspendPreparationStatus", static_cast<UInt32>(suspend_preparation_status), 32);
}

bool SurfaceSerialHubDriver::uartAwake() {
    // VoodooUART publishes its last own-PM stage; none means it never left D0.
    OSObject *stage = uart_controller->copyProperty("TypeCoverUARTPowerStage");
    OSString *text = OSDynamicCast(OSString, stage);
    bool awake_now = !stage || (text && text->isEqualTo("configure-complete"));
    OSSafeReleaseNULL(stage);
    return awake_now;
}

IOReturn SurfaceSerialHubDriver::setPowerState(unsigned long whichState, IOService *whatDevice) {
    if (whatDevice != this)
        return kIOReturnInvalid;
    if (awake_only) {
        if (!power_call) return kIOPMAckImplied; // Initial PM registration.
        IOLockLock(receive_lock);
        if (lifecycle_stopping) { IOLockUnlock(receive_lock); return kIOPMAckImplied; }
        power_target = whichState;
        // maxCapabilityForDomainState ran first for a parent-initiated change.
        if (whichState != 0) power_domain_powered = true;
        power_target_domain_powered = power_domain_powered;
        power_pending = true;
        if (whichState == 0) {
            uint64_t now;
            absolutetime_to_nanoseconds(mach_absolute_time(), &now);
            suspend_deadline_ns = now + uint64_t(SSH_SUSPEND_PROTOCOL_BUDGET_MS) * 1000000ULL;
        } else suspend_deadline_ns = 0;
        thread_call_enter(power_call);
        IOLockUnlock(receive_lock);
        return SSH_PM_ACK_BUDGET_US; // Asynchronous allowance, not a proved execution deadline.
    }
    if (whichState == 0) {
        if (awake) {
            UInt8 ret;
            if (getResponse(SSH_TC_SAM, SSH_TID_PRIMARY, 0, SSH_CID_SAM_DISPLAY_OFF, nullptr, 0, true, &ret, 1) != kIOReturnSuccess || ret != 0)
                DBG_LOG("Unexpected response from display-off notification");
            if (notifySAM(SSH_CID_SAM_D0_EXIT, ret) != kIOReturnSuccess || ret != 0)
                DBG_LOG("Unexpected response from d0-exit notification");
            uart_interrupt->disable();
            awake = false;
            command_gate->runAction(OSMemberFunctionCast(IOCommandGate::Action, this, &SurfaceSerialHubDriver::flushCacheGated));
            DBG_LOG("Going to sleep");
        }
    } else {
        if (!awake) {
            uart_interrupt->enable();
            awake = true;
            UInt8 ret;
            if (notifySAM(SSH_CID_SAM_D0_ENTRY, ret) != kIOReturnSuccess || ret != 0)
                DBG_LOG("Unexpected response from D0-entry notification, ret=%x", ret);
            if (getResponse(SSH_TC_SAM, SSH_TID_PRIMARY, 0, SSH_CID_SAM_DISPLAY_ON, nullptr, 0, true, &ret, 1) != kIOReturnSuccess || ret != 0)
                DBG_LOG("Unexpected response from display-on notification, ret=%x", ret);
            DBG_LOG("Woke up");
        }
    }
    return kIOPMAckImplied;
}

unsigned long SurfaceSerialHubDriver::maxCapabilityForDomainState(IOPMPowerFlags domainState) {
    unsigned long state = super::maxCapabilityForDomainState(domainState);
    if (receive_lock) {
        IOLockLock(receive_lock);
        power_domain_powered = state != 0;
        IOLockUnlock(receive_lock);
    }
    return state;
}

void SurfaceSerialHubDriver::recordPowerTransition(bool on, bool domain_powered, bool was_suspended, bool late, bool prepared) {
    // lifecycle_lock. Which path a PM transition took, for the next field report.
    BigSurfSAM::PowerAction action = BigSurfSAM::powerAction(on, BigSurfSAM::powerOffSource(domain_powered),
        was_suspended, lifecycle_suspended, late, prepared);
    power_log.record(uptimeNs() / 1000000ULL, on, domain_powered, action);
    IOLog("BigSurf TypeCover PM: state %u, domain %s, %s\n", on ? 1U : 0U,
          domain_powered ? "powered" : "off", BigSurfSAM::powerActionName(action));
    OSArray *entries = OSArray::withCapacity(BigSurfSAM::PowerTransitionLog::kCapacity);
    for (unsigned i = 0; entries && i < power_log.size(); ++i) {
        const BigSurfSAM::PowerTransitionLog::Entry &entry = power_log.at(i);
        OSDictionary *d = OSDictionary::withCapacity(5);
        if (!d) continue;
        if (OSNumber *n = OSNumber::withNumber(entry.timeMs, 64)) { d->setObject("TimeMS", n); n->release(); }
        if (OSNumber *n = OSNumber::withNumber(entry.on ? 1ULL : 0ULL, 32)) { d->setObject("Target", n); n->release(); }
        const char *source = entry.on ? "pm" : entry.domainPowered ? "self" : "domain";
        if (OSString *t = OSString::withCString(source)) { d->setObject("Source", t); t->release(); }
        if (OSString *t = OSString::withCString(BigSurfSAM::powerActionName(entry.action))) { d->setObject("Action", t); t->release(); }
        d->setObject("DomainPowered", entry.domainPowered ? kOSBooleanTrue : kOSBooleanFalse);
        entries->setObject(d);
        d->release();
    }
    if (entries) { setProperty("TypeCoverPMTransitions", entries); entries->release(); }
    OSDictionary *counters = OSDictionary::withCapacity(5);
    if (counters) {
        const char *keys[] = {"DomainOffs", "SelfOffs", "Ons", "SuspendFailures", "LateSuspendProtocols"};
        const uint64_t values[] = {power_log.domainOffs, power_log.selfOffs, power_log.ons,
                                   power_log.suspendFailures, power_log.lateProtocols};
        for (unsigned i = 0; i < 5; ++i)
            if (OSNumber *n = OSNumber::withNumber(values[i], 64)) { counters->setObject(keys[i], n); n->release(); }
        setProperty("TypeCoverPMCounters", counters);
        counters->release();
    }
}

void SurfaceSerialHubDriver::releaseResources() {
    IOLockLock(receive_lock);
    lifecycle_stopping = true;
    IOLockUnlock(receive_lock);
    if (power_call) {
        thread_call_cancel_wait(power_call);
        thread_call_free(power_call);
        power_call = nullptr;
    }
    if (lifecycle_call) {
        thread_call_cancel_wait(lifecycle_call);
        thread_call_free(lifecycle_call);
        lifecycle_call = nullptr;
    }

#ifndef BIGSURF_TYPECOVER_CANDIDATE
    if (battery_nub) {
        battery_nub->stop(this);
        battery_nub->detach(this);
        OSSafeReleaseNULL(battery_nub);
    }
#endif
    if (hid_nub) {
        hid_nub->stop(this);
        hid_nub->detach(this);
        OSSafeReleaseNULL(hid_nub);
    }
    EventHandler *h;
    for (int i=0; i < SSH_REQID_MIN; i++) {
        qe_foreach_element_safe(h, &event_handler_lists[i], entry) {
            remqueue(&h->entry);
            delete h;
        }
    }
    while (PendingCommand *cmd = pending_list.first()) destroyCommand(cmd);
    for (int i=0; i < SSH_RING_BUFFER_SIZE; i++) {
        delete[] ring_buffer[i].buffer;
        ring_buffer[i].buffer = nullptr;
    }
    if (uart_interrupt) {
        uart_interrupt->disable();
        work_loop->removeEventSource(uart_interrupt);
        OSSafeReleaseNULL(uart_interrupt);
    }
    if (gpio_interrupt) {
        gpio_interrupt->disable();
        work_loop->removeEventSource(gpio_interrupt);
        OSSafeReleaseNULL(gpio_interrupt);
    }
    if (command_gate) {
        work_loop->removeEventSource(command_gate);
        OSSafeReleaseNULL(command_gate);
    }
    OSSafeReleaseNULL(work_loop);
}

VoodooGPIO* SurfaceSerialHubDriver::getGPIOController() {
#ifdef BIGSURF_TYPECOVER_CANDIDATE
    return nullptr;
#else
    VoodooGPIO* gpio_controller = nullptr;

    // Wait for GPIO controller, up to 1 second
    OSDictionary* name_match = serviceMatching("VoodooGPIO");
    IOService* matched = waitForMatchingService(name_match, 1000000000);
    gpio_controller = OSDynamicCast(VoodooGPIO, matched);
    if (gpio_controller != NULL)
        DBG_LOG("Got GPIO Controller! %s", gpio_controller->getName());
    
    OSSafeReleaseNULL(name_match);
    OSSafeReleaseNULL(matched);

    return gpio_controller;
#endif
}

VoodooUARTController* SurfaceSerialHubDriver::getUARTController() {
#ifdef BIGSURF_TYPECOVER_CANDIDATE
    OSDictionary *matching = serviceMatching("VoodooUARTController");
    if (!matching) return nullptr;
    OSDictionary *properties = OSDictionary::withCapacity(2);
    OSString *source = OSString::withCString("\\_SB.PC00.UA00");
    if (!properties || !source) {
        OSSafeReleaseNULL(properties);
        OSSafeReleaseNULL(source);
        matching->release();
        return nullptr;
    }
    properties->setObject("BigSurfAwakeOnly", kOSBooleanTrue);
    properties->setObject("BigSurfACPIResourceSource", source);
    matching->setObject("IOPropertyMatch", properties);
    source->release();
    properties->release();
    OSIterator *services = getMatchingServices(matching);
    matching->release();
    VoodooUARTController *uart = services ? OSDynamicCast(VoodooUARTController, services->getNextObject()) : nullptr;
    if (uart) uart->retain();
    OSSafeReleaseNULL(services);
    return uart;
#else
    // Wait for UART controller, up to 1 second, try for 5 times
    // Sometimes it takes really a long time for UART to load
    for (int i=0; i < 5; i++) {
        OSDictionary* name_match = serviceMatching("VoodooUARTController");
        IOService* matched = waitForMatchingService(name_match, 1000000000);
        VoodooUARTController* uart = OSDynamicCast(VoodooUARTController, matched);
        OSSafeReleaseNULL(name_match);
        OSSafeReleaseNULL(matched);
        if (uart) {
            DBG_LOG("Got UART Controller! %s", uart->getName());
            return uart;
        }
        IOSleep(1000);
    }

    return nullptr;
#endif
}

IOReturn SurfaceSerialHubDriver::getDeviceResources() {
#ifdef BIGSURF_TYPECOVER_CANDIDATE
    OSObject *result = nullptr;
    if (acpi_device->evaluateObject("_CRS", &result) != kIOReturnSuccess) return kIOReturnNotFound;
    OSData *data = OSDynamicCast(OSData, result);
    BigSurfSAM::UARTResource resource;
    bool valid = data && BigSurfSAM::uartResource(static_cast<const UInt8 *>(data->getBytesNoCopy()), data->getLength(), resource);
    OSSafeReleaseNULL(result);
    if (!valid) return kIOReturnBadArgument;
    baudrate = resource.baudrate;
    data_bits = resource.dataBits;
    stop_bits = resource.stopBits;
    parity = resource.parity;
    flow_control = resource.flowControl;
    fifo_size = 64;
    return kIOReturnSuccess;
#else
    VoodooACPIResourcesParser parser;
    OSObject *result = nullptr;
    OSData *data = nullptr;
    if (acpi_device->evaluateObject("_CRS", &result) != kIOReturnSuccess ||
        !(data = OSDynamicCast(OSData, result))) {
        LOG("Could not find or evaluate _CRS method");
        OSSafeReleaseNULL(result);
        return kIOReturnNotFound;
    }

    UInt8 const* crs = reinterpret_cast<UInt8 const*>(data->getBytesNoCopy());
    UInt32 length = data->getLength();
    parser.parseACPIResources(crs, 0, length);
    OSSafeReleaseNULL(data);
    
    bool candidate = getProperty("BigSurfAwakeOnly") == kOSBooleanTrue;
    if (!parser.found_uart || (!candidate && !parser.found_gpio_interrupts))
        return kIOReturnNoResources;
    
    DBG_LOG("Found valid UART bus and GPIO interrupt!");
//    LOG("resource_consumer %d", parser.uart_info.resource_consumer);
//    LOG("device_initiated %d", parser.uart_info.device_initiated);
//    LOG("flow_control %d", parser.uart_info.flow_control);
//    LOG("stop_bits %d", parser.uart_info.stop_bits);
//    LOG("data_bits %d", parser.uart_info.data_bits);
//    LOG("big_endian %d", parser.uart_info.big_endian);
//    LOG("baudrate %u", parser.uart_info.baudrate);
//    LOG("rx_fifo %d", parser.uart_info.rx_fifo);
//    LOG("tx_fifo %d", parser.uart_info.tx_fifo);
//    LOG("parity %d", parser.uart_info.parity);
//    LOG("dtd_enabled %d", parser.uart_info.dtd_enabled);
//    LOG("ri_enabled %d", parser.uart_info.ri_enabled);
//    LOG("dsr_enabled %d", parser.uart_info.dsr_enabled);
//    LOG("dtr_enabled %d", parser.uart_info.dtr_enabled);
//    LOG("cts_enabled %d", parser.uart_info.cts_enabled);
//    LOG("rts_enabled %d", parser.uart_info.rts_enabled);
    
    baudrate = parser.uart_info.baudrate;
    data_bits = parser.uart_info.data_bits;
    stop_bits = parser.uart_info.stop_bits;
    parity = parser.uart_info.parity;
    flow_control = parser.uart_info.flow_control != 0;
    // For SP6, UART bus reports a rx_fifo of size 32 yet the UART device reports itself with a fifo size 64
    fifo_size = 64; //parser.uart_info.rx_fifo;
    
    gpio_pin = parser.gpio_interrupts.pin_number;
    gpio_irq = 0x00000001; // Set irq type to edge rising
    
    return kIOReturnSuccess;
#endif
}

// UA00 calls under its gate after restoring the port. Queue work only: EC
// requests need that same gate and the receiving workloop to make progress.
IOReturn SurfaceSerialHubDriver::message(UInt32 type, IOService *sender, void *argument) {
    if (type != VoodooUARTController::StandbyTransportReady || sender != uart_controller)
        return super::message(type, sender, argument);
    scheduleLifecycle(0);
    return kIOReturnSuccess;
}

// lifecycle_lock protects the interval and replacement start's wait predicate.
void SurfaceSerialHubDriver::releaseStandbyHold() {
    // The native PM thread records its target before queueing the lifecycle
    // worker. It may already be waiting for this lock at the exit edge.
    IOLockLock(receive_lock);
    if (power_pending) resume_recovery.requestPower(power_target != 0);
    IOLockUnlock(receive_lock);
    standbyHeld = false;
    standbyProvider->removeProperty("BigSurfStandbySAMOwner");
    uart_controller->removeProperty("BigSurfStandbySAMOwner");
    OSSafeReleaseNULL(standbyProvider);
    standbyFence->lock();
    standbyFence->unlockWith(1);
    OSSafeReleaseNULL(standbyFence);
}

// The coordinator sleeps outside the SAM workloop so EC replies can complete.
// stop drains that workloop but leaves the interval handoff on the ACPI nub.
IOReturn SurfaceSerialHubDriver::callPlatformFunction(const OSSymbol *name, bool wait,
        void *edge, void *b, void *c, void *d) {
    if (!name || !name->isEqualTo(bsp::StandbyPeerFunction))
        return super::callPlatformFunction(name, wait, edge, b, c, d);
    if (!awake_only || !lifecycle_lock) return kIOReturnNotReady;
    IOLockLock(lifecycle_lock);
    IOReturn result = kIOReturnSuccess;
    if (edge) {
        auto provider = getProvider();
        if (lifecycleStopping() || !provider || standbyHeld ||
            (!lifecycle_suspended && !uart_connected)) result = kIOReturnNotReady;
        else if (!(standbyFence = IOConditionLock::withCondition(0, false)) ||
                 !provider->setProperty("BigSurfStandbySAMOwner", standbyFence)) {
            OSSafeReleaseNULL(standbyFence);
            result = kIOReturnNoMemory;
        }
        else {
            provider->retain();
            standbyProvider = provider;
            standbyHeld = true;
            if (!uart_controller->setProperty("BigSurfStandbySAMOwner", standbyFence)) result = kIOReturnNoMemory;
            else if (!lifecycle_suspended) {
                if (!provider->setProperty("BigSurfStandbyECRecovery", kOSBooleanTrue)) result = kIOReturnNoMemory;
                else result = setDevicePowerLocked(0, true, true);
            }
        }
    } else {
        if (standbyHeld) releaseStandbyHold();
        if (!lifecycleStopping() && lifecycle_suspended && resume_recovery.requestedOn())
            result = setDevicePowerLocked(1, true, true);
        else if (!lifecycleStopping() && lifecycle_suspended && uart_connected) {
            uart_controller->requestDisconnect(this);
            uart_connected = false;
        }
    }
    IOLockUnlock(lifecycle_lock);
    return result == kIOReturnUnsupported ? kIOReturnDeviceError : result;
}

IOReturn SurfaceSerialHubDriver::setProperties(OSObject *properties) {
    OSDictionary *dictionary = OSDynamicCast(OSDictionary, properties);
    OSString *operation = dictionary ? OSDynamicCast(OSString, dictionary->getObject("TypeCoverDeviceControl")) : nullptr;
    if (!operation) return super::setProperties(properties);
    if (IOUserClient::clientHasPrivilege(current_task(), kIOClientPrivilegeAdministrator) != kIOReturnSuccess)
        return kIOReturnNotPrivileged;
    if (!awake_only || !lifecycle_lock || lifecycleStopping()) return kIOReturnNotReady;
    // "off" sends display-off but not D0-exit: on this Surface the EC stops
    // answering the UART after D0-exit until a platform wake (2026-11-01, kit039),
    // so a device-local on could never reconnect. Diagnostic variants:
    // "off-d0-exit" sends both (system-suspend order), "off-no-notify" neither,
    // "off-keep-uart" sends display-off and leaves the UART in D0.
    const bool keep_uart = operation->isEqualTo("off-keep-uart");
    const bool no_notify = operation->isEqualTo("off-no-notify");
    const bool with_d0_exit = operation->isEqualTo("off-d0-exit");
    if (operation->isEqualTo("off") || operation->isEqualTo("on") || keep_uart || no_notify || with_d0_exit) {
        bool on = operation->isEqualTo("on");
        return BigSurfSAM::serializedLifecycle(
            [&]() { IOLockLock(lifecycle_lock); },
            [&]() { IOLockUnlock(lifecycle_lock); },
            [&]() -> IOReturn {
                if (lifecycleStopping() || standbyHeld) return kIOReturnNotReady;
                resume_recovery.requestLocalPower(on);
                if (on) return setDevicePowerLocked(1);
                skip_display_off = no_notify;
                skip_d0_exit = !with_d0_exit;
                setProperty("TypeCoverLocalOffVariant", keep_uart ? "keep-uart" : no_notify ? "no-notify" : with_d0_exit ? "d0-exit" : "display-off");
                IOReturn preparation = setDevicePowerLocked(0);
                skip_display_off = skip_d0_exit = false;
                if (keep_uart) return preparation;
                lifecycleStage("uart-poweroff-begin");
                IOReturn result = uart_controller->requestLinkPower(false);
                lifecycleStage("uart-poweroff-complete");
                // Linux aborts suspend when display-off/D0-exit fail; a device-local
                // off cannot roll back, so it reports the failure instead.
                return result == kIOReturnSuccess ? preparation : result;
            });
    }
    if (operation->isEqualTo("requery")) { scheduleLifecycle(0); return kIOReturnSuccess; }
    return kIOReturnBadArgument;
}

void SurfaceSerialHubDriver::lifecycleStage(const char *stage) {
    // Transitions only: ordinary reports and KIP queries are silent.
    setProperty("TypeCoverLifecycleStage", stage);
    IOLog("BigSurf TypeCover lifecycle: %s\n", stage);
}

bool SurfaceSerialHubDriver::lifecycleStopping() {
    IOLockLock(receive_lock);
    bool value = lifecycle_stopping;
    IOLockUnlock(receive_lock);
    return value;
}

void SurfaceSerialHubDriver::scheduleLifecycle(unsigned milliseconds) {
    IOLockLock(receive_lock);
    if (!lifecycle_stopping && lifecycle_call) {
        uint64_t deadline;
        clock_interval_to_deadline(milliseconds, kMillisecondScale, &deadline);
        // thread_call_enter_delayed moves a pending call: never postpone a
        // sooner pass (a KIP event's) with a later one (a follow-up's). An
        // earlier pass is safe; publication settles 250 ms on its own.
        if (!lifecycle_due || deadline < lifecycle_due) {
            lifecycle_due = deadline;
            thread_call_enter_delayed(lifecycle_call, deadline);
        }
    }
    IOLockUnlock(receive_lock);
}

IOReturn SurfaceSerialHubDriver::prepareForGPIOPowerOff() {
    if (!awake_only || !lifecycle_lock || !work_loop || work_loop->inGate()) return kIOReturnNotPermitted;
    IOLockLock(lifecycle_lock);
    if (!lifecycle_suspended) gpio_resume_requested = resume_recovery.requestedOn();
    IOReturn status = lifecycleStopping() ? kIOReturnNotReady : setDevicePowerLocked(0, true);
    IOLockUnlock(lifecycle_lock);
    return status;
}

bool SurfaceSerialHubDriver::recoverFromGPIOPowerOn() {
    if (!awake_only || !lifecycle_lock || !work_loop || work_loop->inGate()) return false;
    IOLockLock(lifecycle_lock);
    IOLockLock(receive_lock);
    BigSurfSAM::GPIORecoveryAction action = BigSurfSAM::gpioRecoveryAction(gpio_resume_requested, power_target != 0, power_pending);
    IOLockUnlock(receive_lock);
    bool handled = action != BigSurfSAM::GPIORecoveryAction::WaitForOwnPM || lifecycleStopping();
    if (action == BigSurfSAM::GPIORecoveryAction::Restore && !lifecycleStopping()) setDevicePowerLocked(1, true);
    if (handled) gpio_resume_requested = false;
    IOLockUnlock(lifecycle_lock);
    return handled;
}

void SurfaceSerialHubDriver::powerCall(thread_call_param_t context, thread_call_param_t) {
    SurfaceSerialHubDriver *self = static_cast<SurfaceSerialHubDriver *>(context);
    IOLockLock(self->receive_lock);
    unsigned long target = self->power_target;
    bool domain_powered = self->power_target_domain_powered;
    IOLockUnlock(self->receive_lock);
    IOLockLock(self->lifecycle_lock);
    if (!self->lifecycleStopping()) {
        bool was_suspended = self->lifecycle_suspended;
        bool quiet = target == 0 && !BigSurfSAM::notifyECOnPowerOff(BigSurfSAM::powerOffSource(domain_powered));
        self->skip_display_off = self->skip_d0_exit = self->skip_wake_arm = quiet;
        uint32_t sleep_type = 0;
        if (target == 0) if (IOPMrootDomain *root = getPMRootDomain()) {
            OSNumber *number = OSDynamicCast(OSNumber, root->getProperty("IOPMSystemSleepType"));
            if (number) sleep_type = number->unsigned32BitValue();
        }
        self->hibernate_entry = target == 0 &&
            BigSurfSAM::suspendPlan(BigSurfSAM::powerOffSource(domain_powered), sleep_type).disableAllEvents;
        self->setProperty("TypeCoverSuspendHibernate", self->hibernate_entry);
        self->late_suspend_ran = false;
        IOReturn status = self->setDevicePowerLocked(target, true);
        self->skip_display_off = self->skip_d0_exit = self->skip_wake_arm = false;
        self->hibernate_entry = false;
        self->recordPowerTransition(target != 0, domain_powered, was_suspended,
                                    self->late_suspend_ran, status == kIOReturnSuccess);
    }
    IOLockUnlock(self->lifecycle_lock);
    IOLockLock(self->receive_lock);
    bool acknowledge = self->power_pending;
    self->power_pending = false;
    IOLockUnlock(self->receive_lock);
    if (acknowledge) self->acknowledgeSetPowerState();
}

void SurfaceSerialHubDriver::lifecycleCall(thread_call_param_t context, thread_call_param_t) {
    SurfaceSerialHubDriver *self = static_cast<SurfaceSerialHubDriver *>(context);
    // From here on a new request schedules a new pass.
    IOLockLock(self->receive_lock);
    self->lifecycle_due = 0;
    IOLockUnlock(self->receive_lock);
    IOLockLock(self->lifecycle_lock);
    self->setLifecycleThread(current_thread());
    unsigned delay = 0;
    if (self->standbyHeld && self->standbyFence->getCondition() == 1)
        self->releaseStandbyHold();
    if (!self->lifecycleStopping() && !self->standbyHeld && self->resume_recovery.requestedOn()) {
        if (self->lifecycle_suspended) self->recoverCover();
        else {
            // Linux resumes clients after attempting notifier restoration. Do
            // not strand keyboard input on a BAT error; retry unknown BAT state
            // on a follow-up pass while preserving all current subscriber intents.
            bool battery = self->restoreBatteryEvents();
            self->updateCover();
            delay = self->lifecycleFollowUpMs(battery);
            // Linux delivers CONNECTION_CHANGED to the KIP hub and to the tablet
            // switch notifier; the posture client settles its state from here.
            IOLockLock(self->receive_lock);
            const bool connection = self->kip_connection_notify;
            self->kip_connection_notify = false;
            IOLockUnlock(self->receive_lock);
            if (connection) self->messageClients(kBigSurfSAMMessageCoverConnection);
        }
        self->publishLifecycleDiagnostics();
        if (self->lifecycle_suspended) delay = self->resume_recovery.retryDelayMs();
    }
    // Event-driven, as Linux: no pass runs again unless this one left work.
    bool reschedule = delay && !self->lifecycleStopping() && self->resume_recovery.requestedOn();
    self->setLifecycleThread(nullptr);
    IOLockUnlock(self->lifecycle_lock);
    if (reschedule) self->scheduleLifecycle(delay);
}

unsigned SurfaceSerialHubDriver::lifecycleFollowUpMs(bool battery_restored) {
    // lifecycle_lock held. See PassFollowUp (CoverLifecycle.hpp).
    IOLockLock(receive_lock);
    UInt64 epoch = cover_epoch.snapshot();
    bool hint = hid_hot_removed_hint;
    uint64_t published_at = hid_published_ns;
    IOLockUnlock(receive_lock);
    uint64_t watchdog_ms = BigSurfSAM::StartWatchdog::None;
    // A start in progress requests its own pass when it ends (SurfaceHIDNub).
    if (hid_nub && !hid_nub->driverStarting()) {
        uint64_t ns = start_watchdog.remainingNs(true, hid_nub->driverStarted(), uptimeNs(), published_at);
        if (ns != BigSurfSAM::StartWatchdog::None) watchdog_ms = (ns + 999999ULL) / 1000000ULL;
    }
    bool unresolved = !battery_restored || hint || cover_settled_epoch != epoch;
    unsigned delay = pass_follow_up.delayMs(unresolved, epoch, watchdog_ms);
    setProperty("TypeCoverLifecycleFollowUpMS", delay, 32);
    return delay;
}

IOReturn SurfaceSerialHubDriver::notifySAM(UInt8 cid, UInt8 &status) {
    status = 0;
    if ((cid == SSH_CID_SAM_D0_ENTRY || cid == SSH_CID_SAM_D0_EXIT) && !d0_notifications_supported)
        return kIOReturnSuccess;
    IOReturn result = BigSurfSAM::retryRequest([&]() {
        status = 0;
        return getResponse(SSH_TC_SAM, SSH_TID_PRIMARY, 0, cid, nullptr, 0, true, &status, 1);
    }, [](IOReturn result) { return result == kIOReturnTimeout || result == kIOReturnIOError; });
    // A complete nonzero firmware reply is a protocol error, not retryable I/O.
    return result == kIOReturnSuccess && status != 0 ? kIOReturnIOError : result;
}

bool SurfaceSerialHubDriver::queryCover(bool &connected) {
    UInt8 state = 0;
    IOReturn status = BigSurfSAM::retryRequest([&]() {
        return getResponse(SSH_TC_KIP, SSH_TID_PRIMARY, 0, 0x2c, nullptr, 0, true, &state, 1);
    }, [](IOReturn result) { return result == kIOReturnTimeout || result == kIOReturnIOError; });
    setProperty("TypeCoverKIPQueryStatus", static_cast<UInt32>(status), 32);
    ++lifecycle_counters.queries;
    if (status != kIOReturnSuccess) { ++lifecycle_counters.query_failures; return false; }
    connected = state != 0;
    if (!connected) ++lifecycle_counters.query_disconnected;
    if (state != last_kip_state) {
        if (last_kip_state != 0xff) ++lifecycle_counters.kip_state_changes;
        last_kip_state = state;
        setProperty("TypeCoverKIPLastState", state, 8);
    }
    setProperty("TypeCoverConnected", connected);
    return true;
}

void SurfaceSerialHubDriver::removeHIDNub(bool hot_removed) {
    // Drain input first; terminate synchronously off the SAM workloop so HID
    // clients unregister before descriptors/report storage can be destroyed.
    if (!hid_nub) return;
    SurfaceHIDNub *previous = hid_nub;
    if (hot_removed) {
        // Linux ssam_device_mark_hot_removed: the old children's requests fail
        // fast and their event disables are skipped.
        previous->markHotRemoved();
        runClientAction([](OSObject *, void *argument, void *, void *, void *) -> IOReturn {
            static_cast<SurfaceSerialHubDriver *>(argument)->hid_events_hot_removed = true;
            return kIOReturnSuccess;
        }, this);
    }
    lifecycleStage("hid-close-begin");
    previous->notifyInputClosed();
    lifecycleStage("hid-close-complete");
    // Serialize clearing the pointer with KIP callbacks on the SAM gate.
    runClientAction([](OSObject *, void *argument, void *, void *, void *) -> IOReturn {
        static_cast<SurfaceSerialHubDriver *>(argument)->hid_nub = nullptr;
        return kIOReturnSuccess;
    }, this);
    lifecycleStage("hid-terminate-begin");
    previous->terminate(kIOServiceSynchronous);
    lifecycleStage("hid-terminate-complete");
    previous->release();
    if (hot_removed)
        runClientAction([](OSObject *, void *argument, void *, void *, void *) -> IOReturn {
            static_cast<SurfaceSerialHubDriver *>(argument)->hid_events_hot_removed = false;
            return kIOReturnSuccess;
        }, this);
    hid_input_open = false;
    setProperty("TypeCoverHIDInputOpen", false);
    setProperty("TypeCoverHIDPublished", false);
}

void SurfaceSerialHubDriver::closeHIDInput() {
    // Unknown cover state (failed query) or a deferred removal: release held
    // input but keep the children. Detach itself removes them (updateCover);
    // the earlier willTerminate panic (#52) came from VoodooInput's trackpoint
    // subtree, which Surface providers no longer create.
    if (!hid_nub || !hid_input_open) return;
    lifecycleStage("hid-input-close");
    hid_nub->notifyInputClosed();
    hid_input_open = false;
    setProperty("TypeCoverHIDInputOpen", false);
}

void SurfaceSerialHubDriver::reopenHIDInput() {
    // Re-enable firmware HID events in case SAM dropped them with the cover.
    bool events = restoreEventRegistrations();
    setProperty("TypeCoverReopenEventsRestored", events);
    lifecycleStage("hid-input-open");
    hid_nub->notifyInputOpened();
    hid_input_open = true;
    setProperty("TypeCoverHIDInputOpen", true);
}

bool SurfaceSerialHubDriver::takeHotRemovedHint() {
    IOLockLock(receive_lock);
    bool hint = hid_hot_removed_hint;
    hid_hot_removed_hint = false;
    IOLockUnlock(receive_lock);
    return hint;
}

void SurfaceSerialHubDriver::markHotRemoved() {
    IOLockLock(receive_lock);
    hid_hot_removed_hint = true;
    IOLockUnlock(receive_lock);
}

void SurfaceSerialHubDriver::updateCover() {
    IOLockLock(receive_lock);
    UInt64 generation = cover_epoch.snapshot();
    IOLockUnlock(receive_lock);
    ++lifecycle_counters.updates;
    bool connected = false;
    bool queried = queryCover(connected);
    // The hint survives a failed query; it is consumed only by a real answer.
    bool hot_removed = queried && takeHotRemovedHint();
    if (queried && connected && hid_nub && !hot_removed) {
        IOLockLock(receive_lock);
        uint64_t published_at = hid_published_ns;
        IOLockUnlock(receive_lock);
        if (hid_nub->driverStarted()) {
            if (start_watchdog.count()) setProperty("TypeCoverStartWatchdogAttempts", 0ULL, 32);
            start_watchdog.reset();
        }
        else if (!hid_nub->driverStarting() && start_watchdog.due(true, false, uptimeNs(), published_at)) {
            // The nub has no SurfaceHIDDriver: no keyboard, no touchpad, and
            // IOKit never retries a failed start. Re-create it.
            start_watchdog.fired();
            ++lifecycle_counters.hid_start_watchdog;
            setProperty("TypeCoverStartWatchdogAttempts", start_watchdog.count(), 32);
            lifecycleStage("hid-start-watchdog");
            hot_removed = true;
        }
    }
    BigSurfSAM::CoverPlan plan = BigSurfSAM::planCover(queried, connected, hot_removed,
        hid_nub != nullptr, hid_input_open, published_epoch == generation);
    // A failed query keeps the children and their input (Linux
    // ssam_hub_update_workfn returns); a disconnect event already closed input.
    if (plan.removeChildren && hid_nub && hid_nub->driverStarted()) {
        // #52: terminating a started HID subtree still panics in
        // IOHIDDevice::willTerminate on a freed device (build 016 detach;
        // kit 108 touch re-probe twice on 2026-11-04, RDI 0x200000001). The
        // freed object is not identified. Keep the children, as build 018
        // did: release held input now and, once connected, reopen it (events
        // re-enabled, touchpad mode written again on input-open).
        ++lifecycle_counters.hid_terminations_avoided;
        if (!connected && detach_cycle.keptDisconnected()) ++lifecycle_counters.hid_detaches_kept;
        lifecycleStage("hid-keep-children");
        closeHIDInput();
        plan.removeChildren = false;
        plan.publish = false;
        plan.reopen = connected;
    }
    if (plan.removeChildren) {
        IOLockLock(receive_lock);
        bool pm_pending = power_pending;
        IOLockUnlock(receive_lock);
        if (pm_pending) {
            // Do not terminate a PM child while our own transition awaits its
            // acknowledgement; release input and retry on the next pass.
            ++lifecycle_counters.removals_deferred;
            closeHIDInput();
            markHotRemoved();
            return;
        }
        if (!hid_nub->beginRemoval()) {
            // SurfaceHIDDriver::start can still attach or roll back HID
            // devices; terminating now let that rollback free a device the
            // terminate walk was visiting. The nub requests a pass when the
            // start ends; the hint makes that pass remove the children.
            ++lifecycle_counters.removals_deferred;
            markHotRemoved();
            lifecycleStage("hid-remove-deferred-start");
            return;
        }
        ++lifecycle_counters.hid_terminations;
        removeHIDNub(true);
    }
    if (plan.unchanged) {
        ++lifecycle_counters.hid_reopens_unneeded;
        published_epoch = generation;
        cover_settled_epoch = generation;
        return;
    }
    if (!plan.publish && !plan.reopen) {
        if (queried) cover_settled_epoch = generation;
        return;
    }
    // Linux's KIP hub requires 250ms after a connection. Query again after
    // settling: event payloads are hints, never permission to publish children.
    IOSleep(250);
    if (!queryCover(connected) || !connected) return;
    IOLockLock(receive_lock);
    bool current = cover_epoch.accepts(generation, true, connected) && !hid_hot_removed_hint;
    IOLockUnlock(receive_lock);
    // A newer detach/attach hint scheduled its own pass; let it decide.
    if (!current) return;
    if (plan.reopen) {
        // Power resume: the same devices stay published; events and input reopen.
        ++lifecycle_counters.hid_reopens;
        reopenHIDInput();
        if (detach_cycle.reopened()) ++lifecycle_counters.hid_reattach_reopens;
        published_epoch = generation;
        cover_settled_epoch = generation;
        return;
    }
    // Before the pointer is published: a KIP connect event that sees the new
    // nub must also see a fresh publication time (no spurious missed-disconnect).
    IOLockLock(receive_lock);
    hid_published_ns = uptimeNs();
    IOLockUnlock(receive_lock);
    bool published = publishNubs();
    if (published) {
        ++lifecycle_counters.hid_publications;
        if (plan.removeChildren) ++lifecycle_counters.hid_reprobes;
        // Which watchdog attempt created this nub (0: not a watchdog re-probe).
        if (hid_nub) hid_nub->setProperty("TypeCoverStartWatchdogAttempt", start_watchdog.count(), 32);
        lifecycleStage(plan.removeChildren ? "hid-reprobe-published" : "hid-published");
        hid_input_open = true;
        setProperty("TypeCoverHIDInputOpen", true);
        IOLockLock(receive_lock);
        hid_published_ns = uptimeNs();
        IOLockUnlock(receive_lock);
    } else ++lifecycle_counters.hid_publication_failures;
    IOLockLock(receive_lock);
    bool stale = !cover_epoch.accepts(generation, true, connected);
    IOLockUnlock(receive_lock);
    if (stale) closeHIDInput();
    if (published && !stale) published_epoch = cover_settled_epoch = generation;
    setProperty("TypeCoverHIDPublished", hid_nub != nullptr);
}

bool SurfaceSerialHubDriver::requestCoverReprobe(bool limited) {
    if (!awake_only || !receive_lock) return false;
    IOLockLock(receive_lock);
    bool admitted = !lifecycle_stopping && (limited ?
        reprobe_limiter.admit(uptimeNs(), hid_nub != nullptr, hid_published_ns) : hid_nub != nullptr);
    if (admitted) {
        ++lifecycle_counters.reprobe_requests;
        hid_hot_removed_hint = true;
        cover_epoch.invalidate();
    } else ++lifecycle_counters.reprobe_requests_rejected;
    IOLockUnlock(receive_lock);
    if (admitted) scheduleLifecycle(0);
    return admitted;
}

uint64_t SurfaceSerialHubDriver::uptimeNs() {
    uint64_t now, ns;
    clock_get_uptime(&now);
    absolutetime_to_nanoseconds(now, &ns);
    return ns;
}

void SurfaceSerialHubDriver::recordEvent(const SurfaceSerialCommand *command, UInt16 length) {
    // SAM gate (workloop). Header fields only; the payload is never copied.
    BigSurfSAM::EventHeader header;
    header.tc = command->target_category;
    header.tid = command->target_id_in;
    header.iid = command->instance_id;
    header.cid = command->command_id;
    header.rqid = command->request_id;
    header.length = length;
    header.time_ns = uptimeNs();
    event_diagnostics.record(header, SSH_TC_HID);
}

static OSDictionary *eventHeaderDictionary(const BigSurfSAM::EventHeader &header) {
    OSDictionary *entry = OSDictionary::withCapacity(7);
    if (!entry) return nullptr;
    const char *keys[] = {"TC", "TID", "IID", "CID", "RQID", "Length", "TimeNS"};
    const UInt64 values[] = {header.tc, header.tid, header.iid, header.cid, header.rqid, header.length, header.time_ns};
    for (unsigned i = 0; i < 7; ++i) {
        OSNumber *number = OSNumber::withNumber(values[i], i < 4 ? 8 : (i < 6 ? 16 : 64));
        if (number) { entry->setObject(keys[i], number); number->release(); }
    }
    return entry;
}

template<size_t N>
static OSArray *eventRingArray(const BigSurfSAM::EventRing<N> &ring) {
    BigSurfSAM::EventHeader headers[N];
    size_t count = ring.snapshot(headers, N);
    OSArray *array = OSArray::withCapacity(count ? static_cast<unsigned>(count) : 1);
    if (!array) return nullptr;
    for (size_t i = 0; i < count; ++i) {
        OSDictionary *entry = eventHeaderDictionary(headers[i]);
        if (entry) { array->setObject(entry); entry->release(); }
    }
    return array;
}

void SurfaceSerialHubDriver::publishLifecycleDiagnostics() {
    // lifecycle_lock: once per lifecycle pass, and when the registry is read.
    if (!command_gate) return;
    runClientAction([](OSObject *, void *argument, void *, void *, void *) -> IOReturn {
        SurfaceSerialHubDriver *self = static_cast<SurfaceSerialHubDriver *>(argument);
        self->event_snapshot = self->event_diagnostics;
        return kIOReturnSuccess;
    }, this);
    IOLockLock(receive_lock);
    LifecycleCounters counters = lifecycle_counters;
    IOLockUnlock(receive_lock);
    if (!counters_published || memcmp(&counters, &published_counters, sizeof(counters))) {
        const char *names[] = {"KIPConnectionEvents", "KIPDisconnectEvents", "KIPConnectEvents",
            "KIPConnectWhilePublished", "PostureEvents", "PostureDisconnectEvents",
            "ReprobeRequests", "ReprobeRequestsRejected", "KIPQueries", "KIPQueryFailures",
            "KIPQueryDisconnected", "KIPStateChanges", "LifecycleUpdates", "HIDTerminations",
            "HIDPublications", "HIDPublicationFailures", "HIDReprobes", "HIDReopens", "HIDRemovalsDeferred",
            "HIDStartWatchdogReprobes", "HIDTerminationsAvoided", "HIDDetachesKept", "HIDReattachReopens",
            "HIDReopensUnneeded"};
        const uint64_t values[] = {counters.kip_connection_events, counters.kip_disconnect_events,
            counters.kip_connect_events, counters.kip_connect_while_published, counters.posture_events,
            counters.posture_disconnect_events, counters.reprobe_requests, counters.reprobe_requests_rejected,
            counters.queries, counters.query_failures, counters.query_disconnected, counters.kip_state_changes,
            counters.updates, counters.hid_terminations, counters.hid_publications,
            counters.hid_publication_failures, counters.hid_reprobes, counters.hid_reopens,
            counters.removals_deferred, counters.hid_start_watchdog, counters.hid_terminations_avoided,
            counters.hid_detaches_kept, counters.hid_reattach_reopens, counters.hid_reopens_unneeded};
        static_assert(sizeof(names) / sizeof(names[0]) == sizeof(values) / sizeof(values[0]), "counter names");
        static_assert(sizeof(values) == sizeof(LifecycleCounters), "every lifecycle counter is published");
        OSDictionary *dictionary = OSDictionary::withCapacity(sizeof(values) / sizeof(values[0]));
        if (dictionary) {
            for (unsigned i = 0; i < sizeof(values) / sizeof(values[0]); ++i) {
                OSNumber *number = OSNumber::withNumber(values[i], 64);
                if (number) { dictionary->setObject(names[i], number); number->release(); }
            }
            setProperty("TypeCoverLifecycleCounters", dictionary);
            dictionary->release();
            published_counters = counters;
            counters_published = true;
        }
    }
    const BigSurfSAM::EventDiagnostics &events = event_snapshot;
    if (events.version() == published_event_version) return;
    published_event_version = events.version();
    setProperty("SAMEventsTotal", events.recent.recorded(), 64);
    setProperty("SAMEventsUnhandled", events.unhandled, 64);
    setProperty("SAMEventTupleOverflow", events.tuples.overflowed(), 64);
    OSArray *recent = eventRingArray(events.recent);
    if (recent) { setProperty("SAMRecentEvents", recent); recent->release(); }
    OSArray *recentNonHID = eventRingArray(events.recentNonHID);
    if (recentNonHID) { setProperty("SAMRecentNonHIDEvents", recentNonHID); recentNonHID->release(); }
    OSArray *tuples = OSArray::withCapacity(events.tuples.size() ? static_cast<unsigned>(events.tuples.size()) : 1);
    if (tuples) {
        for (size_t i = 0; i < events.tuples.size(); ++i) {
            const auto &tuple = events.tuples.at(i);
            OSDictionary *entry = OSDictionary::withCapacity(5);
            if (!entry) continue;
            const char *keys[] = {"TC", "TID", "IID", "CID", "Count"};
            const UInt64 values[] = {tuple.tc, tuple.tid, tuple.iid, tuple.cid, tuple.count};
            for (unsigned k = 0; k < 5; ++k) {
                OSNumber *number = OSNumber::withNumber(values[k], k < 4 ? 8 : 64);
                if (number) { entry->setObject(keys[k], number); number->release(); }
            }
            tuples->setObject(entry);
            entry->release();
        }
        setProperty("SAMEventCounts", tuples);
        tuples->release();
    }
}

unsigned SurfaceSerialHubDriver::eventReferences(SurfaceSerialEventRegistryType type, UInt8 tc, UInt8 iid) {
    unsigned references = tc == SSH_TC_BAT && battery_event_direct[type][iid] ? 1 : 0;
    EventHandler *handler;
    qe_foreach_element(handler, &event_handler_lists[tc], entry)
        if (handler->registry_type == type && handler->target_iid == iid) ++references;
    return references;
}

IOReturn SurfaceSerialHubDriver::syncBatteryEvent(SurfaceSerialEventRegistryType type, UInt8 iid, bool force) {
    // Caller owns the event-update lease, including across getResponse sleeps.
    return battery_event_power[type][iid].sync(eventReferences(type, SSH_TC_BAT, iid),
        battery_events_suppressed, kIOReturnSuccess,
        [&](bool enable) { return sendEventCommand(type, SSH_TC_BAT, iid, enable); }, force);
}

IOReturn SurfaceSerialHubDriver::suppressBatteryEvents() {
    return runClientAction([](OSObject *, void *argument, void *, void *, void *) -> IOReturn {
        SurfaceSerialHubDriver *self = static_cast<SurfaceSerialHubDriver *>(argument);
        BigSurfSAM::EventUpdate<IOCommandGate> update(self->command_gate, self->event_update_busy,
            self->event_update_callers, &self->waiting_list, THREAD_UNINT);
        self->battery_events_suppressed = true;
        IOReturn result = kIOReturnSuccess;
        for (unsigned type = 0; type < SurfaceSerialEventTypeCount; ++type)
            for (unsigned iid = 0; iid < 256; ++iid) {
                IOReturn status = self->syncBatteryEvent(static_cast<SurfaceSerialEventRegistryType>(type), iid);
                if (result == kIOReturnSuccess) result = status;
            }
        self->setProperty("TypeCoverBatteryEventsSuppressed", result == kIOReturnSuccess);
        return result;
    }, this);
}

bool SurfaceSerialHubDriver::restoreBatteryEvents() {
    IOReturn result = runClientAction([](OSObject *, void *argument, void *, void *, void *) -> IOReturn {
        SurfaceSerialHubDriver *self = static_cast<SurfaceSerialHubDriver *>(argument);
        BigSurfSAM::EventUpdate<IOCommandGate> update(self->command_gate, self->event_update_busy,
            self->event_update_callers, &self->waiting_list, THREAD_UNINT);
        self->battery_events_suppressed = false;
        IOReturn result = kIOReturnSuccess;
        for (unsigned type = 0; type < SurfaceSerialEventTypeCount; ++type)
            for (unsigned iid = 0; iid < 256; ++iid) {
                IOReturn status = self->syncBatteryEvent(static_cast<SurfaceSerialEventRegistryType>(type), iid);
                if (result == kIOReturnSuccess) result = status;
            }
        self->setProperty("TypeCoverBatteryEventsSuppressed", false);
        self->setProperty("TypeCoverBatteryEventsRestoreReady", result == kIOReturnSuccess);
        return result;
    }, this);
    return result == kIOReturnSuccess;
}

bool SurfaceSerialHubDriver::restoreEventRegistrations() {
    IOReturn result = runClientAction([](OSObject *, void *argument, void *, void *, void *) -> IOReturn {
        SurfaceSerialHubDriver *self = static_cast<SurfaceSerialHubDriver *>(argument);
        BigSurfSAM::EventUpdate<IOCommandGate> update(self->command_gate, self->event_update_busy,
            self->event_update_callers, &self->waiting_list, THREAD_UNINT);
        self->battery_events_suppressed = false;
        bool batteryReady = true;
        IOReturn result = kIOReturnSuccess;
        for (unsigned tc = 1; tc < SSH_REQID_MIN; ++tc) {
            // Scalar intent snapshot, deduplicated by exact registry/category/IID.
            // No borrowed handler crosses a firmware wait. Registration changes
            // wait for this lease, not merely the command gate's current entry.
            bool desired[SurfaceSerialEventTypeCount][256] {};
            EventHandler *handler;
            qe_foreach_element(handler, &self->event_handler_lists[tc], entry)
                desired[handler->registry_type][handler->target_iid] = true;
            for (unsigned type = 0; type < SurfaceSerialEventTypeCount; ++type)
                for (unsigned iid = 0; iid < 256; ++iid) {
                    auto registry = static_cast<SurfaceSerialEventRegistryType>(type);
                    IOReturn status = kIOReturnSuccess;
                    if (tc == SSH_TC_BAT)
                        status = self->syncBatteryEvent(registry, iid, self->eventReferences(registry, tc, iid) != 0);
                    else if (desired[type][iid]) status = self->sendEventCommand(registry, tc, iid, true);
                    if (tc == SSH_TC_BAT && status != kIOReturnSuccess) batteryReady = false;
                    if (result == kIOReturnSuccess) result = status;
                }
        }
        self->setProperty("TypeCoverBatteryEventsSuppressed", false);
        self->setProperty("TypeCoverBatteryEventsRestoreReady", batteryReady);
        return result;
    }, this);
    return result == kIOReturnSuccess;
}

// Linux ssam_notifier_disable_registered (hibernation entry): every event the
// clients registered, battery included, and the hub's own KIP events. The
// restore path re-enables all of them (restoreLink, restoreEventRegistrations).
IOReturn SurfaceSerialHubDriver::disableEventRegistrations() {
    IOReturn result = runClientAction([](OSObject *, void *argument, void *, void *, void *) -> IOReturn {
        SurfaceSerialHubDriver *self = static_cast<SurfaceSerialHubDriver *>(argument);
        BigSurfSAM::EventUpdate<IOCommandGate> update(self->command_gate, self->event_update_busy,
            self->event_update_callers, &self->waiting_list, THREAD_UNINT);
        self->battery_events_suppressed = true;
        IOReturn result = kIOReturnSuccess;
        for (unsigned tc = 1; tc < SSH_REQID_MIN; ++tc) {
            bool desired[SurfaceSerialEventTypeCount][256] {};
            EventHandler *handler;
            qe_foreach_element(handler, &self->event_handler_lists[tc], entry)
                desired[handler->registry_type][handler->target_iid] = true;
            for (unsigned type = 0; type < SurfaceSerialEventTypeCount; ++type)
                for (unsigned iid = 0; iid < 256; ++iid) {
                    auto registry = static_cast<SurfaceSerialEventRegistryType>(type);
                    IOReturn status = kIOReturnSuccess;
                    const UInt8 category = static_cast<UInt8>(tc), instance = static_cast<UInt8>(iid);
                    if (tc == SSH_TC_BAT) status = self->syncBatteryEvent(registry, instance);
                    else if (desired[type][iid] && !(tc == SSH_TC_KIP && registry == SurfaceSerialEventHostManagedV1 && iid == 0))
                        status = self->sendEventCommand(registry, category, instance, false);
                    if (result == kIOReturnSuccess) result = status;
                }
        }
        IOReturn kip = self->sendEventCommand(SurfaceSerialEventHostManagedV1, SSH_TC_KIP, 0, false);
        if (result == kIOReturnSuccess) result = kip;
        self->setProperty("TypeCoverBatteryEventsSuppressed", true);
        self->setProperty("TypeCoverSuspendEventsDisabled", result == kIOReturnSuccess);
        return result;
    }, this);
    return result;
}

bool SurfaceSerialHubDriver::recoverCover(bool defer_children) {
    // All callers hold lifecycle_lock, preventing duplicate concurrent restores.
    bool restored = resume_recovery.recover(lifecycle_suspended,
        [&]() { return restoreUART(); },
        [&]() { return restoreLink(); },
        [&]() {
            // A SurfaceHIDDriver start refused during the outage is not the
            // cover's fault: give the start watchdog its full budget again; it
            // re-probes a driverless nub on the first pass after restoration.
            if (start_watchdog.count()) setProperty("TypeCoverStartWatchdogAttempts", 0ULL, 32);
            start_watchdog.reset();
            if (!defer_children) updateCover();
            setProperty("TypeCoverDeviceSuspended", false);
        });
    setProperty("TypeCoverResumeRetryDelayMS", lifecycle_suspended ? resume_recovery.retryDelayMs() : 0, 32);
    return restored;
}

bool SurfaceSerialHubDriver::restoreUART() {
    lifecycleStage("uart-poweron-begin");
    IOReturn status = uart_controller->requestLinkPower(true);
    lifecycleStage("uart-poweron-complete");
    setProperty("TypeCoverUARTPowerOnStatus", static_cast<UInt32>(status), 32);
    return status == kIOReturnSuccess;
}

bool SurfaceSerialHubDriver::restoreLink() {
    // A failed partial resume may already have disarmed wake or sent display-on.
    // Never reuse the previous off's successful preparation result afterward.
    suspend_preparation_status = kIOReturnNotReady;
    setProperty("TypeCoverSuspendPreparationStatus", static_cast<UInt32>(suspend_preparation_status), 32);
    setProperty("TypeCoverSuspendProtocolReady", false);
    lifecycleStage("sam-restore-begin");
    command_gate->runAction(OSMemberFunctionCast(IOCommandGate::Action, this, &SurfaceSerialHubDriver::flushCacheGated));
    IOLockLock(receive_lock);
    awake = true;
    IOLockUnlock(receive_lock);
    if (!uart_connected) uart_connected = uart_controller->requestConnect(this,
        OSMemberFunctionCast(VoodooUARTController::MessageHandler, this, &SurfaceSerialHubDriver::bufferReceived),
        baudrate, data_bits, stop_bits, parity, flow_control) == kIOReturnSuccess;
    messageClients(kBigSurfSAMMessageDisarmWake);
    UInt32 version = 0;
    UInt8 ret = 0;
    // After D0-exit, D0-entry goes first (Linux resume/thaw); a VERSION with no
    // answer gets one D0-entry plus a VERSION retry. VERSION establishes
    // liveness. Like Linux resume/complete, D0-entry and display-on/event-
    // restore failures are diagnostic, not fatal. Attempt BAT restoration
    // before Ready/refresh, then retry failures on the worker.
    bool early = BigSurfSAM::d0EntryBeforeVersion(d0_exit_sent);
    BigSurfSAM::LinkProbe<IOReturn> probe;
    probe.d0 = kIOReturnNotReady;
    if (uart_connected)
        probe = BigSurfSAM::probeLink<IOReturn>(kIOReturnSuccess, d0_exit_sent,
            [&]() { return notifySAM(SSH_CID_SAM_D0_ENTRY, ret); },
            [&]() { return getResponse(SSH_TC_SAM, SSH_TID_PRIMARY, 0, SSH_CID_SAM_VERSION, nullptr, 0, true,
                                       reinterpret_cast<UInt8 *>(&version), sizeof(version)); });
    if (probe.d0Sent)
        setProperty(early ? "TypeCoverResumeD0EntryFirstStatus" : "TypeCoverResumeD0EntryRetryStatus",
                    probe.d0 == kIOReturnSuccess ? UInt32(ret) : UInt32(probe.d0), 32);
    if (probe.d0Sent && probe.d0 == kIOReturnSuccess) { d0_exit_sent = false; ec_off_notified = false; }
    bool restored = probe.alive;
    if (restored) {
        ec_off_notified = false;
        IOReturn d0 = probe.d0Sent && probe.d0 == kIOReturnSuccess ? kIOReturnSuccess : notifySAM(SSH_CID_SAM_D0_ENTRY, ret);
        if (d0 == kIOReturnSuccess) d0_exit_sent = false;
        setProperty("TypeCoverResumeD0EntryStatus", d0 == kIOReturnSuccess ? UInt32(ret) : UInt32(d0), 32);
        IOReturn on = notifySAM(SSH_CID_SAM_DISPLAY_ON, ret);
        setProperty("TypeCoverResumeDisplayOnStatus", on == kIOReturnSuccess ? UInt32(ret) : UInt32(on), 32);
        restored = sendEventCommand(SurfaceSerialEventHostManagedV1, SSH_TC_KIP, 0, true) == kIOReturnSuccess;
        if (restored) setProperty("TypeCoverResumeEventRestoreFailed", !restoreEventRegistrations());
        // The display peer can return an error and retain the restore for a
        // retry. A live VERSION alone does not release queued keyboard events.
        if (getProvider()->getProperty("BigSurfStandbyECRecovery") == kOSBooleanTrue) {
            if (on == kIOReturnSuccess && d0 == kIOReturnSuccess)
                getProvider()->removeProperty("BigSurfStandbyECRecovery");
            else restored = false;
        }
    }
    setProperty("TypeCoverResumeLinkReady", restored);
    if (!restored) {
        if (uart_connected) uart_controller->requestDisconnect(this);
        uart_connected = false;
        IOLockLock(receive_lock);
        awake = false;
        IOLockUnlock(receive_lock);
    }
    if (restored) {
        runClientAction([](OSObject *, void *argument, void *, void *, void *) -> IOReturn {
            SurfaceSerialHubDriver *self = static_cast<SurfaceSerialHubDriver *>(argument);
            self->clients_ready = true;
            self->command_gate->commandWakeup(&self->clients_ready);
            return kIOReturnSuccess;
        }, this);
        messageClients(kBigSurfSAMMessageReady);
    }
    lifecycleStage(restored ? "sam-restore-complete" : "sam-restore-failed");
    return restored;
}

bool SurfaceSerialHubDriver::publishNubs() {
    if (!work_loop || work_loop->onThread() || work_loop->inGate()) {
        LOG("Refusing synchronous nub initialization from the SAM workloop/gate");
        return false;
    }
#ifndef BIGSURF_TYPECOVER_CANDIDATE
    if (!awake_only) {
    battery_nub = OSTypeAlloc(SurfaceBatteryNub);
    if (!battery_nub || !battery_nub->init() || !battery_nub->attach(this)) {
        LOG("Failed to init Surface Battery nub!");
        OSSafeReleaseNULL(battery_nub);
    } else {
        if (!battery_nub->start(this)) {
            LOG("Failed to attach Surface Battery nub!");
            battery_nub->detach(this);
            OSSafeReleaseNULL(battery_nub);
        } else
            DBG_LOG("Surface Battery nub published!");
    }
    
    }
#endif
    if (stopping || !awake || hid_nub) return false;
    SurfaceHIDNub *candidate = OSTypeAlloc(SurfaceHIDNub);
    if (!candidate || !candidate->init() || !candidate->attach(this)) {
        LOG("Failed to init Surface HID nub!");
        OSSafeReleaseNULL(candidate);
        return !awake_only;
    } else {
        if (!candidate->start(this)) {
            LOG("Failed to initialize Surface HID descriptors");
            candidate->detach(this);
            OSSafeReleaseNULL(candidate);
            return !awake_only;
        } else
            DBG_LOG("Surface HID nub published!");
    }
    runClientAction([](OSObject *, void *argument, void *child, void *, void *) -> IOReturn {
        static_cast<SurfaceSerialHubDriver *>(argument)->hid_nub = static_cast<SurfaceHIDNub *>(child);
        return kIOReturnSuccess;
    }, this, candidate);
    return true;
}

void SurfaceSerialHubDriver::gpioWakeUp(IOInterruptEventSource *sender, int count) {
    LOG("GPIO wake up event happened!");
}

#ifndef BIGSURF_TYPECOVER_CANDIDATE
IOReturn SurfaceSerialHubDriver::enableInterrupt(int source) {
    return gpio_controller->enableInterrupt(gpio_pin);
}

IOReturn SurfaceSerialHubDriver::disableInterrupt(int source) {
    return gpio_controller->disableInterrupt(gpio_pin);
}

IOReturn SurfaceSerialHubDriver::getInterruptType(int source, int* interrupt_type) {
    return gpio_controller->getInterruptType(gpio_pin, interrupt_type);
}

IOReturn SurfaceSerialHubDriver::registerInterrupt(int source, OSObject *target, IOInterruptAction handler, void *refcon) {
    gpio_controller->setInterruptTypeForPin(gpio_pin, gpio_irq);
    return gpio_controller->registerInterrupt(gpio_pin, target, handler, refcon);
}

IOReturn SurfaceSerialHubDriver::unregisterInterrupt(int source) {
    return gpio_controller->unregisterInterrupt(gpio_pin);
}

#else
IOReturn SurfaceSerialHubDriver::enableInterrupt(int) { return kIOReturnUnsupported; }
IOReturn SurfaceSerialHubDriver::disableInterrupt(int) { return kIOReturnUnsupported; }
IOReturn SurfaceSerialHubDriver::getInterruptType(int, int *) { return kIOReturnUnsupported; }
IOReturn SurfaceSerialHubDriver::registerInterrupt(int, OSObject *, IOInterruptAction, void *) { return kIOReturnUnsupported; }
IOReturn SurfaceSerialHubDriver::unregisterInterrupt(int) { return kIOReturnUnsupported; }
#endif

bool SurfaceSerialHubDriver::serializeProperties(OSSerialize *s) const {
    // Built when the registry is read, never on the receive path.
    SurfaceSerialHubDriver *self = const_cast<SurfaceSerialHubDriver *>(this);
    self->publishInvalidFrameLog();
    // Lifecycle and event counters were refreshed by the 1 Hz pass; passes are
    // now event-driven. A running pass (or stop) holds the lock and publishes.
    if (self->lifecycle_lock && IOLockTryLock(self->lifecycle_lock)) {
        if (!self->lifecycleStopping()) self->publishLifecycleDiagnostics();
        IOLockUnlock(self->lifecycle_lock);
    }
    return super::serializeProperties(s);
}

void SurfaceSerialHubDriver::publishInvalidFrameLog() {
    if (!receive_lock) return;
    BigSurfSAM::InvalidFrameLog log;
    IOLockLock(receive_lock);
    log = invalid_frame_log;
    IOLockUnlock(receive_lock);
    if (log.total == published_invalid_frames) return;
    OSArray *entries = OSArray::withCapacity(BigSurfSAM::InvalidFrameLog::Entries);
    if (!entries) return;
    for (size_t i = 0; i < log.size(); ++i) {
        const BigSurfSAM::InvalidFrameLog::Entry &e = log.at(i);
        OSDictionary *entry = OSDictionary::withCapacity(7);
        if (!entry) continue;
        const char *keys[] = {"TimeNs", "Used", "Expected", "InFlight"};
        const UInt64 values[] = {e.timeNs, e.used, e.expected, e.inFlight};
        for (unsigned k = 0; k < 4; ++k) {
            OSNumber *number = OSNumber::withNumber(values[k], 64);
            if (number) { entry->setObject(keys[k], number); number->release(); }
        }
        OSString *reason = OSString::withCString(BigSurfSAM::invalidReasonName(e.reason));
        if (reason) { entry->setObject("Reason", reason); reason->release(); }
        // SYN and frame header only (type, length, sequence, header CRC).
        OSData *header = OSData::withBytes(e.header, sizeof(e.header));
        if (header) { entry->setObject("Header", header); header->release(); }
        OSObject *syn = e.hasEmbeddedSyn ? static_cast<OSObject *>(OSNumber::withNumber(e.embeddedSyn, 32))
                                         : static_cast<OSObject *>(OSString::withCString("none"));
        if (syn) { entry->setObject("EmbeddedSYN", syn); syn->release(); }
        entries->setObject(entry);
        entry->release();
    }
    setProperty("SAMInvalidFrameLog", entries);
    entries->release();
    setProperty("SAMInvalidFrameLogTotal", log.total, 64);
    published_invalid_frames = log.total;
}

void SurfaceSerialHubDriver::publishDiagnostics() {
    UInt64 drops;
    IOLockLock(receive_lock);
    drops = ring_drops;
    IOLockUnlock(receive_lock);
    const UInt64 values[] = {drops, invalid_frames, tx_failures, ack_timeouts, retries, response_timeouts, decoder.crcErrors, decoder.malformedFrames, ack_waits, ack_completed, ack_cancelled,
        pending_list.inFlightHigh(), request_slots.high(), request_slot_waits, duplicate_frames, ack_send_failures,
        receive_delay.max_ns / 1000, receive_delay.late, ack_send.max_ns / 1000, ack_send.late,
        request_stats.max_ns / 1000, request_stats.late, request_stats.failures, request_stats.streak, request_stats.streak_high,
        request_stats.streak_high_start_ns, request_stats.streak_high_end_ns, request_stats.last_failure_ns,
        frame_send.max_ns / 1000, frame_send.late, event_dispatch.max_ns / 1000, event_dispatch.late, event_dispatch_max_tc};
    const char *names[] = {"SAMRingDrops", "SAMInvalidFrames", "SAMTransmitFailures", "SAMACKTimeouts", "SAMRetries", "SAMResponseTimeouts", "SAMCRCErrors", "SAMMalformedFrames", "SAMACKWaits", "SAMACKCompleted", "SAMACKCancelled",
        "SAMUnackedFramesHigh", "SAMPendingRequestsHigh", "SAMRequestSlotWaits", "SAMDuplicateFrames", "SAMACKSendFailures",
        "SAMReceiveDelayMaxUs", "SAMReceiveLateChunks", "SAMACKSendMaxUs", "SAMACKSendLate",
        "SAMRequestMaxUs", "SAMRequestLate", "SAMRequestFailures", "SAMRequestFailStreak", "SAMRequestFailStreakHigh",
        "SAMRequestFailStreakHighStartNs", "SAMRequestFailStreakHighEndNs", "SAMLastRequestFailureNs",
        "SAMFrameSendMaxUs", "SAMFrameSendLate", "SAMEventDispatchMaxUs", "SAMEventDispatchLate", "SAMEventDispatchMaxTC"};
    static_assert(sizeof(values) / sizeof(values[0]) == sizeof(published_diagnostics) / sizeof(published_diagnostics[0]), "one published slot per counter");
    for (unsigned i = 0; i < sizeof(values) / sizeof(values[0]); ++i) {
        if (!diagnostics_published || published_diagnostics[i] != values[i]) {
            published_diagnostics[i] = values[i];
            setProperty(names[i], values[i], 64);
        }
    }
    diagnostics_published = true;
}
