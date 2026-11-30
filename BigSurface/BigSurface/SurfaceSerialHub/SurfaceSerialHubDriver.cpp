//
//  SurfaceSerialHubDriver.cpp
//  SurfaceSerialHub
//
//  Created by Xavier on 2021/10/29.
//  Copyright © 2021 Xia Shangning. All rights reserved.
//
//  The packet and request handling follows Linux
//  drivers/platform/surface/aggregator/ssh_packet_layer.c and ssh_request_layer.c
//

#include "SurfaceSerialHubDriver.hpp"
#include "../../../Dependencies/VoodooSerial/VoodooSerial/ACPIParser/VoodooACPIResourcesParser.hpp"
#include "../SurfaceSerialHubDevices/SurfaceBatteryNub.hpp"
#include "../SurfaceSerialHubDevices/SurfaceHIDNub.hpp"

#define SSH_MSG_LEN_HEADER      (sizeof(SurfaceSerialMessage))      // SYN + frame + frame CRC
#define SSH_MSG_LEN(payload)    (SSH_MSG_LEN_HEADER + (payload) + 2)  // ... + payload + payload CRC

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

#define SAM_PERF            SurfaceSAMFeaturePerformanceMode
#define SAM_BAT             (SurfaceSAMFeatureBattery | SAM_PERF)
#define SAM_BAT_FAN         (SAM_BAT | SurfaceSAMFeatureFanProfile | SurfaceSAMFeatureFanSpeed | SurfaceSAMFeatureThermalSensors)
#define SAM_HID             (SurfaceSAMFeatureHIDKeyboard | SurfaceSAMFeatureHIDTouchpad)
#define SAM_HID_TID1        SurfaceSAMFeatureHIDTarget1

struct SurfaceModelConfig {
    const char *hub_id;     // _HID of the SSAM platform hub
    const char *model;
    UInt32 features;
};

/*
 * See Linux drivers/platform/surface/surface_aggregator_registry.c. The Pro 8 and later type
 * cover (KIP hub) and the Book 3 base keyboard (BAS hub) are the same HID devices; models
 * without SAM HID have their keyboard and touchpad on USB or I2C.
 */
static const SurfaceModelConfig surface_models[] = {
    {"MSHW0081", "Surface Pro 4/5/6",               SAM_PERF},
    {"MSHW0111", "Surface Pro 6",                   SAM_PERF},
    {"MSHW0107", "Surface Book 2",                  SAM_PERF},
    {"MSHW0086", "Surface Laptop",                  SAM_PERF | SurfaceSAMFeatureLegacyKeyboard},
    {"MSHW0112", "Surface Laptop 2",                SAM_PERF | SurfaceSAMFeatureLegacyKeyboard},
    {"MSHW0116", "Surface Pro 7",                   SAM_BAT},
    {"MSHW0119", "Surface Pro 7+",                  SAM_BAT},
    {"MSHW0263", "Surface Pro 8",                   SAM_BAT | SAM_HID},
    {"MSHW0343", "Surface Pro 9",                   SAM_BAT_FAN | SAM_HID},
    {"MSHW0510", "Surface Pro 10",                  SAM_BAT_FAN | SAM_HID},
    {"MSHW0117", "Surface Book 3",                  SAM_BAT | SAM_HID},
    {"MSHW0114", "Surface Laptop 3 (13\", Intel)",  SAM_BAT | SAM_HID},
    {"MSHW0110", "Surface Laptop 3/4 (15\", AMD)",  SAM_BAT | SAM_HID},
    {"MSHW0250", "Surface Laptop 4 (13\", Intel)",  SAM_BAT | SAM_HID},
    {"MSHW0350", "Surface Laptop 5",                SAM_BAT_FAN | SAM_HID},
    {"MSHW0530", "Surface Laptop 6",                SAM_BAT_FAN | SAM_HID},
    {"MSHW0118", "Surface Laptop Go",               SAM_BAT},
    {"MSHW0290", "Surface Laptop Go 2",             SAM_BAT},
    {"MSHW0440", "Surface Laptop Go 3",             SAM_BAT},
    {"MSHW0123", "Surface Laptop Studio",           SAM_BAT | SAM_HID | SAM_HID_TID1},
    {"MSHW0360", "Surface Laptop Studio 2",         SAM_BAT_FAN | SurfaceSAMFeatureHIDKeyboard | SAM_HID_TID1},
};

OSDefineMetaClassAndAbstractStructors(SurfaceSerialHubClient, IOService);

#define super IOService
OSDefineMetaClassAndStructors(SurfaceSerialHubDriver, IOService);

static void err_dump(const char *name, const char *str, const UInt8 *buffer, UInt16 len) {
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

#pragma mark - Receive path

void SurfaceSerialHubDriver::setAwake(bool state) {
    // Under the FIFO lock so that no bytes are queued after flushGated() emptied it
    IOSimpleLockLock(rx_fifo_lock);
    awake = state;
    IOSimpleLockUnlock(rx_fifo_lock);
}

void SurfaceSerialHubDriver::bufferReceived(VoodooUARTController *sender, UInt8 *buffer, UInt16 length) {
    if (!length)
        return;

    // Runs on the UART work loop: only queue the bytes, they are parsed on our work loop
    IOSimpleLockLock(rx_fifo_lock);
    if (!awake) {
        IOSimpleLockUnlock(rx_fifo_lock);
        return;
    }
    UInt32 space = SSH_RX_FIFO_SIZE - rx_fifo_count;
    if (length > space) {
        rx_fifo_overrun = true;
        length = space;
    }
    UInt32 tail = (rx_fifo_head + rx_fifo_count) % SSH_RX_FIFO_SIZE;
    for (UInt16 i = 0; i < length; i++)
        rx_fifo[(tail + i) % SSH_RX_FIFO_SIZE] = buffer[i];
    rx_fifo_count += length;
    IOSimpleLockUnlock(rx_fifo_lock);

    uart_interrupt->interruptOccurred(nullptr, this, 0);
}

void SurfaceSerialHubDriver::processReceivedBuffer(IOInterruptEventSource *sender, int count) {
    // A provider-less interrupt event source cannot be disabled, so check here
    if (!awake)
        return;
    bool overrun = false;
    do {
        IOSimpleLockLock(rx_fifo_lock);
        UInt32 n = min(rx_fifo_count, (UInt32)(SSH_RX_BUF_SIZE - rx_len));
        for (UInt32 i = 0; i < n; i++)
            rx_buf[rx_len + i] = rx_fifo[(rx_fifo_head + i) % SSH_RX_FIFO_SIZE];
        rx_fifo_head = (rx_fifo_head + n) % SSH_RX_FIFO_SIZE;
        rx_fifo_count -= n;
        overrun |= rx_fifo_overrun;
        rx_fifo_overrun = false;
        IOSimpleLockUnlock(rx_fifo_lock);
        rx_len += n;

        parseReceivedData();
    } while (rx_fifo_count && rx_len < SSH_RX_BUF_SIZE);

    if (overrun)
        LOG("Receive FIFO overrun, data lost!");
}

/*
 * Consume complete messages from rx_buf. Messages are delimited by their length
 * field, the SYN sequence is only searched for between messages or after a corrupted
 * one, so payload bytes that happen to look like a SYN are never mistaken for one.
 */
void SurfaceSerialHubDriver::parseReceivedData() {
    UInt16 pos = 0;

    while (pos < rx_len) {
        // Find SYN
        UInt16 start = pos;
        while (pos + 1 < rx_len && !(rx_buf[pos] == SSH_SYN_BYTE_1 && rx_buf[pos+1] == SSH_SYN_BYTE_2))
            pos++;
        if (pos + 1 >= rx_len) {
            // No SYN; keep a trailing first SYN byte as it may be completed by the next chunk
            if (rx_buf[rx_len-1] != SSH_SYN_BYTE_1)
                pos = rx_len;
            if (pos != start) {
                err_dump(getName(), "Discarding data without frame start", rx_buf + start, pos - start);
                sendControlFrame(SSH_FRAME_TYPE_NAK, 0);
            }
            break;
        }
        if (pos != start) {
            // Unexpected data where a frame should start: ask SAM to resend what we have not ACKed
            err_dump(getName(), "Invalid start of frame, skipping", rx_buf + start, pos - start);
            sendControlFrame(SSH_FRAME_TYPE_NAK, 0);
        }

        UInt16 avail = rx_len - pos;
        if (avail < SSH_MSG_LEN(0))
            break;      // wait for the frame header

        SurfaceSerialMessage *msg = reinterpret_cast<SurfaceSerialMessage *>(rx_buf + pos);
        if (msg->frame_crc != crc_ccitt_false(CRC_INITIAL, rx_buf + pos + 2, sizeof(SurfaceSerialFrame))) {
            err_dump(getName(), "Frame CRC error!", rx_buf + pos, min(avail, (UInt16)SSH_MSG_LEN_HEADER));
            pos += 2;   // skip SYN and search for the next one
            continue;
        }

        UInt32 msg_len = SSH_MSG_LEN(msg->frame.length);
        if (msg_len > SSH_RX_BUF_SIZE) {
            LOG("Frame too large: %u bytes", msg_len);
            pos += 2;
            continue;
        }
        if (avail < msg_len)
            break;      // wait for the rest of the payload

        UInt8 *payload = rx_buf + pos + SSH_MSG_LEN_HEADER;
        UInt16 payload_crc;
        memcpy(&payload_crc, payload + msg->frame.length, sizeof(payload_crc));
        if (payload_crc != crc_ccitt_false(CRC_INITIAL, payload, msg->frame.length)) {
            err_dump(getName(), "Payload CRC error!", rx_buf + pos, msg_len);
            pos += 2;
            continue;
        }

        processFrame(rx_buf + pos, msg_len);
        pos += msg_len;
    }

    if (pos > 0) {
        rx_len -= pos;
        memmove(rx_buf, rx_buf + pos, rx_len);
    }
    if (rx_len == SSH_RX_BUF_SIZE) {
        // Cannot happen with valid data since every frame fits, drop the garbage
        LOG("Receive buffer full without a valid frame, dropping");
        rx_len = 0;
    }
}

void SurfaceSerialHubDriver::resetSeqHistory() {
    for (int i = 0; i < SSH_SEQ_HISTORY; i++)
        rx_seq_history[i] = SSH_SEQ_INVALID;
    rx_seq_history_pos = 0;
}

bool SurfaceSerialHubDriver::isRetransmission(UInt8 seq_id) {
    for (int i = 0; i < SSH_SEQ_HISTORY; i++) {
        if (rx_seq_history[i] == seq_id)
            return true;
    }
    rx_seq_history[rx_seq_history_pos] = seq_id;
    rx_seq_history_pos = (rx_seq_history_pos + 1) % SSH_SEQ_HISTORY;
    return false;
}

void SurfaceSerialHubDriver::processFrame(UInt8 *message, UInt16 length) {
    SurfaceSerialMessage *msg = reinterpret_cast<SurfaceSerialMessage *>(message);
    UInt8 *payload = message + SSH_MSG_LEN_HEADER;

    switch (msg->frame.type) {
        case SSH_FRAME_TYPE_ACK:
            if (tx_inflight && tx_inflight->seq_id == msg->frame.seq_id)
                completeInflightPacket(true);
            else
                DBG_LOG("Warning, no pending packet found for ACK with seq_id %d", msg->frame.seq_id);
            break;
        case SSH_FRAME_TYPE_NAK:
            LOG("Warning, NAK received! Resending pending packet");
            // Out of tries: the last transmission may still be ACKed, leave it to the timeout
            if (tx_inflight && tx_inflight->tries < SSH_MAX_PACKET_TRIES)
                retransmit_timer->setTimeoutUS(1);
            break;
        case SSH_FRAME_TYPE_DATA_SEQ:
            sendControlFrame(SSH_FRAME_TYPE_ACK, msg->frame.seq_id);
            /*
             * SAM resends a sequenced frame if our ACK got lost. Only sequenced frames can be
             * checked: some models send every unsequenced frame with SEQ=0.
             */
            if (isRetransmission(msg->frame.seq_id)) {
                DBG_LOG("Ignoring repeated data packet seq_id %d", msg->frame.seq_id);
                break;
            }
            processCommand(msg->frame.type, payload, msg->frame.length);
            break;
        case SSH_FRAME_TYPE_DATA_NSQ:
            processCommand(msg->frame.type, payload, msg->frame.length);
            break;
        default:
            err_dump(getName(), "Unknown frame type!", message, length);
            break;
    }
}

void SurfaceSerialHubDriver::processCommand(UInt8 frame_type, UInt8 *payload, UInt16 length) {
    if (length < sizeof(SurfaceSerialCommand) || payload[0] != SSH_PAYLOAD_TYPE_COMMAND) {
        err_dump(getName(), "Invalid command payload!", payload, length);
        return;
    }
    SurfaceSerialCommand *command = reinterpret_cast<SurfaceSerialCommand *>(payload);
    UInt8 *rx_data = command->data;
    UInt16 rx_data_len = length - sizeof(SurfaceSerialCommand);

    // Like Linux' ssh_rtl_rx_command(), only commands addressed to the host are ours
    if (command->target_id_out != SSH_TID_HOST) {
        DBG_LOG("Dropping command for tid %x (tc %x, cid %x)", command->target_id_out, command->target_category, command->command_id);
        return;
    }

    if (command->request_id >= SSH_REQID_MIN) {     // a response
        WaitingRequest *req;
        qe_foreach_element_safe(req, &waiting_list, entry) {
            if (req->rqid == command->request_id) {
                req->received_len = rx_data_len;
                if (rx_data_len && req->buffer_len)
                    memcpy(req->buffer, rx_data, min(rx_data_len, req->buffer_len));
                req->completed = true;
                remqueue(&req->entry);
                req->queued = false;
                releasePending();
                command_gate->commandWakeup(req);
                return;
            }
        }
        DBG_LOG("Warning, received response for unknown request id %d (tc %x, cid %x)", command->request_id, command->target_category, command->command_id);
        return;
    }

    // an event, its request id is the target category it was enabled with
    bool handled = false;
    EventHandler *h;
    qe_foreach_element(h, &event_handler_lists[command->request_id], entry) {
        if (h->target_iid == 0 || h->target_iid == command->instance_id) {
            h->client->eventReceived(command->target_category, command->target_id_in, command->instance_id, command->command_id, rx_data, rx_data_len);
            handled = true;
        }
    }
    if (!handled)
        DBG_LOG("Warning, unhandled event rqid %d (tc %x, tid %x, iid %x, cid %x)", command->request_id, command->target_category, command->target_id_in, command->instance_id, command->command_id);
}

#pragma mark - Transmit path

IOReturn SurfaceSerialHubDriver::sendControlFrame(UInt8 type, UInt8 seq_id) {
    UInt8 buffer[SSH_MSG_LEN(0)];
    SurfaceSerialMessage *msg = reinterpret_cast<SurfaceSerialMessage *>(buffer);
    msg->syn = SSH_SYN_BYTES;
    msg->frame.type = type;
    msg->frame.length = 0;
    msg->frame.seq_id = seq_id;
    msg->frame_crc = crc_ccitt_false(CRC_INITIAL, buffer+2, sizeof(SurfaceSerialFrame));
    buffer[SSH_MSG_LEN_HEADER] = 0xFF;
    buffer[SSH_MSG_LEN_HEADER+1] = 0xFF;
    return uart_controller ? uart_controller->transmitData(buffer, sizeof(buffer)) : kIOReturnNotReady;
}

UInt16 SurfaceSerialHubDriver::sendCommand(UInt8 tc, UInt8 tid, UInt8 iid, UInt8 cid, UInt8 *payload, UInt16 payload_len, bool seq) {
    // Clients may call in while we are torn down (e.g. a property set from user space)
    if (stopping)
        return 0;
    Request rq = {};
    rq.tc = tc;
    rq.tid = tid;
    rq.iid = iid;
    rq.cid = cid;
    rq.payload = payload;
    rq.payload_len = payload_len;
    rq.seq = seq;
    rq.wait = false;
    rq.ack = seq;   // like Linux, a request without response is done once SAM ACKed it

    IOReturn ret = kIOReturnTimeout;
    for (int tries = 0; tries < SSH_REQUEST_TRIES && ret == kIOReturnTimeout; tries++)
        ret = command_gate->runAction(OSMemberFunctionCast(IOCommandGate::Action, this, &SurfaceSerialHubDriver::submitRequestGated), &rq);
    if (ret != kIOReturnSuccess) {
        LOG("Sending command failed for tc %x, tid %x, iid %x, cid %x (status %x)!", tc, tid, iid, cid, ret);
        return 0;
    }
    return rq.rqid;
}

IOReturn SurfaceSerialHubDriver::getResponse(UInt8 tc, UInt8 tid, UInt8 iid, UInt8 cid, UInt8 *payload, UInt16 payload_len, bool seq, UInt8 *buffer, UInt16 buffer_len, UInt16 *received_len, UInt8 tries) {
    if (stopping)
        return kIOReturnNotReady;
    Request rq = {};
    rq.tc = tc;
    rq.tid = tid;
    rq.iid = iid;
    rq.cid = cid;
    rq.payload = payload;
    rq.payload_len = payload_len;
    rq.seq = seq;
    rq.wait = true;
    rq.buffer = buffer;
    rq.buffer_len = buffer ? buffer_len : 0;

    // Retry on timeouts like Linux' ssam_retry(), every request sent through here is a query
    IOReturn ret = kIOReturnTimeout;
    for (int try_no = 1; try_no <= tries && ret == kIOReturnTimeout; try_no++) {
        ret = command_gate->runAction(OSMemberFunctionCast(IOCommandGate::Action, this, &SurfaceSerialHubDriver::submitRequestGated), &rq);
        if (ret == kIOReturnTimeout)
            LOG("Timeout waiting for response to tc %x, tid %x, iid %x, cid %x (try %d of %d)", tc, tid, iid, cid, try_no, tries);
    }
    if (ret != kIOReturnSuccess)
        return ret;

    // A shorter response is normal (e.g. HID feature reports), callers check what they need
    if (rq.received_len > rq.buffer_len)
        DBG_LOG("Warning, response of %d bytes truncated to %d for tc %x, cid %x!", rq.received_len, rq.buffer_len, tc, cid);
    if (received_len)
        *received_len = rq.received_len;
    return kIOReturnSuccess;
}

IOReturn SurfaceSerialHubDriver::notifySAM(UInt8 cid, const char *what) {
    // State notifications are also sent while going to sleep, after `awake` is cleared
    Request rq = {};
    UInt8 ret = 0xff;
    rq.tc = SSH_TC_SAM;
    rq.tid = SSH_TID_PRIMARY;
    rq.cid = cid;
    rq.seq = true;
    rq.wait = true;
    rq.force = true;
    rq.buffer = &ret;
    rq.buffer_len = 1;

    IOReturn status = kIOReturnTimeout;
    for (int tries = 0; tries < SSH_REQUEST_TRIES && status == kIOReturnTimeout; tries++)
        status = command_gate->runAction(OSMemberFunctionCast(IOCommandGate::Action, this, &SurfaceSerialHubDriver::submitRequestGated), &rq);
    if (status != kIOReturnSuccess || rq.received_len != 1 || ret != 0) {
        LOG("Unexpected response from %s notification (status %x, ret %x)", what, status, ret);
        return status != kIOReturnSuccess ? status : kIOReturnError;
    }
    return kIOReturnSuccess;
}

void SurfaceSerialHubDriver::releasePending() {
    pending_requests--;
    command_gate->commandWakeup(&pending_requests);
}

IOReturn SurfaceSerialHubDriver::waitForRequestSlot(Request *rq) {
    // Like Linux' SSH_RTL_MAX_PENDING, SAM only gets a few requests to answer at a time
    while (pending_requests >= SSH_MAX_PENDING) {
        command_gate->commandSleep(&pending_requests, THREAD_UNINT);
        if ((!awake && !rq->force) || !uart_controller)
            return kIOReturnNotReady;
    }
    return kIOReturnSuccess;
}

IOReturn SurfaceSerialHubDriver::submitRequestGated(Request *rq) {
    if ((!awake && !rq->force) || !uart_controller)
        return kIOReturnNotReady;
    if (rq->payload_len > SSH_RX_BUF_SIZE - SSH_MSG_LEN(sizeof(SurfaceSerialCommand)))
        return kIOReturnNoSpace;
    // Like Linux, requests count as pending until answered, or until ACKed if no answer is expected
    bool counted = rq->wait || rq->ack;
    if (counted && waitForRequestSlot(rq) != kIOReturnSuccess)
        return kIOReturnNotReady;

    UInt16 payload_len = sizeof(SurfaceSerialCommand) + rq->payload_len;
    UInt16 len = SSH_MSG_LEN(payload_len);
    Packet *pkt = new Packet;
    if (!pkt)
        return kIOReturnNoMemory;
    pkt->buffer = new UInt8[len];
    if (!pkt->buffer) {
        delete pkt;
        return kIOReturnNoMemory;
    }
    pkt->len = len;

    SurfaceSerialMessage *msg = reinterpret_cast<SurfaceSerialMessage *>(pkt->buffer);
    msg->syn = SSH_SYN_BYTES;
    msg->frame.type = rq->seq ? SSH_FRAME_TYPE_DATA_SEQ : SSH_FRAME_TYPE_DATA_NSQ;
    msg->frame.length = payload_len;
    msg->frame.seq_id = pkt->seq_id = seq_counter.getID();
    msg->frame_crc = crc_ccitt_false(CRC_INITIAL, pkt->buffer+2, sizeof(SurfaceSerialFrame));

    SurfaceSerialCommand *cmd = reinterpret_cast<SurfaceSerialCommand *>(msg->payload);
    cmd->type = SSH_PAYLOAD_TYPE_COMMAND;
    cmd->target_category = rq->tc;
    cmd->target_id_out = rq->tid;
    cmd->target_id_in = 0x00;
    cmd->instance_id = rq->iid;
    cmd->request_id = rq->rqid = req_counter.getID();
    cmd->command_id = rq->cid;
    if (rq->payload_len > 0)
        memcpy(cmd->data, rq->payload, rq->payload_len);
    UInt16 payload_crc = crc_ccitt_false(CRC_INITIAL, msg->payload, payload_len);
    memcpy(cmd->data + rq->payload_len, &payload_crc, sizeof(payload_crc));

    // Register for the response before anything is sent, so it cannot be missed
    WaitingRequest w = {};
    if (rq->wait) {
        w.rqid = rq->rqid;
        w.buffer = rq->buffer;
        w.buffer_len = rq->buffer_len;
        enqueue(&waiting_list, &w.entry);
        w.queued = true;
        /*
         * Like Linux, the response timeout only starts once the packet was ACKed, and the packet
         * timeout once it is sent (transmitNextPacket()); until then the request may wait behind
         * other packets and their retransmissions.
         */
        w.acked = !rq->seq;
        clock_interval_to_deadline(rq->seq ? SSH_TX_QUEUE_TIMEOUT : SSH_RESPONSE_TIMEOUT, kMillisecondScale, &w.deadline);
        pkt->waiter = &w;
    } else if (rq->ack) {
        // Only the ACK is awaited, the waiter is not in waiting_list
        clock_interval_to_deadline(SSH_TX_QUEUE_TIMEOUT, kMillisecondScale, &w.deadline);
        pkt->waiter = &w;
    }
    if (counted)
        pending_requests++;

    if (rq->seq) {
        enqueue(&tx_queue, &pkt->entry);
        if (!tx_inflight)
            transmitNextPacket();
    } else {
        IOReturn ret = uart_controller->transmitData(pkt->buffer, pkt->len);
        delete[] pkt->buffer;
        delete pkt;
        if (ret != kIOReturnSuccess) {
            LOG("Sending NSQ command failed for tc %x, cid %x!", rq->tc, rq->cid);
            if (w.queued)
                remqueue(&w.entry);
            if (counted)
                releasePending();
            return ret;
        }
    }

    if (rq->ack && !rq->wait) {
        // Ends when the packet was ACKed or given up (also by flushGated())
        while (!w.acked && !w.tx_failed && !deadlinePassed(&w))
            command_gate->commandSleep(&w, w.deadline, THREAD_UNINT);
        detachWaiter(&w);
        releasePending();
        if (w.acked)
            return kIOReturnSuccess;
        return awake || rq->force ? kIOReturnTimeout : kIOReturnAborted;
    }
    if (!rq->wait)
        return kIOReturnSuccess;

    // Ends when the response arrived, the packet was given up, or flushGated() dropped the request
    // The deadline moves when the packet is sent and when it is ACKed, then we sleep again
    while (!w.completed && w.queued && !w.tx_failed && !deadlinePassed(&w))
        command_gate->commandSleep(&w, w.deadline, THREAD_UNINT);
    detachWaiter(&w);
    if (!w.completed) {
        if (w.queued) {
            remqueue(&w.entry);
            releasePending();
        }
        return awake || rq->force ? kIOReturnTimeout : kIOReturnAborted;
    }
    rq->received_len = w.received_len;
    return kIOReturnSuccess;
}

bool SurfaceSerialHubDriver::deadlinePassed(WaitingRequest *w) {
    UInt64 now;
    clock_get_uptime(&now);
    return now >= w->deadline;
}

void SurfaceSerialHubDriver::detachWaiter(WaitingRequest *w) {
    // The waiter lives on the stack of submitRequestGated(), no packet may keep pointing to it
    if (tx_inflight && tx_inflight->waiter == w)
        tx_inflight->waiter = nullptr;
    Packet *pkt;
    qe_foreach_element_safe(pkt, &tx_queue, entry) {
        if (pkt->waiter != w)
            continue;
        if (w->completed) {
            pkt->waiter = nullptr;
        } else {
            // Nobody waits for it any more, do not send it (a retry queues a fresh one)
            remqueue(&pkt->entry);
            delete[] pkt->buffer;
            delete pkt;
        }
    }
}

void SurfaceSerialHubDriver::transmitNextPacket() {
    while (!tx_inflight && !queue_empty(&tx_queue)) {
        Packet *pkt;
        queue_remove_first(&tx_queue, pkt, Packet *, entry);
        tx_inflight = pkt;
        pkt->tries = 1;
        // Like Linux, the packet timeout starts with its first transmission, not when it was queued
        if (pkt->waiter)
            clock_interval_to_deadline(SSH_PACKET_TIMEOUT, kMillisecondScale, &pkt->waiter->deadline);
        if (!uart_controller || uart_controller->transmitData(pkt->buffer, pkt->len) != kIOReturnSuccess)
            DBG_LOG("Sending SEQ packet %d failed, will retry", pkt->seq_id);
        retransmit_timer->setTimeoutMS(SSH_ACK_TIMEOUT);
    }
}

void SurfaceSerialHubDriver::completeInflightPacket(bool acked) {
    retransmit_timer->cancelTimeout();
    WaitingRequest *w = tx_inflight->waiter;
    if (w) {
        if (acked) {
            w->acked = true;
            clock_interval_to_deadline(SSH_RESPONSE_TIMEOUT, kMillisecondScale, &w->deadline);
        } else
            w->tx_failed = true;
        command_gate->commandWakeup(w);
    }
    delete[] tx_inflight->buffer;
    delete tx_inflight;
    tx_inflight = nullptr;
    transmitNextPacket();
}

void SurfaceSerialHubDriver::retransmitTimeout(IOTimerEventSource *timer) {
    Packet *pkt = tx_inflight;
    if (!pkt)
        return;

    if (pkt->tries >= SSH_MAX_PACKET_TRIES) {
        SurfaceSerialCommand *cmd = reinterpret_cast<SurfaceSerialCommand *>(pkt->buffer + SSH_MSG_LEN_HEADER);
        LOG("Receive no ACK for command tc %x, tid %x, cid %x, iid %x!", cmd->target_category, cmd->target_id_out, cmd->command_id, cmd->instance_id);
        completeInflightPacket(false);   // give up, a waiting request fails right away
        return;
    }

    pkt->tries++;
    DBG_LOG("Resending packet %d, try %d", pkt->seq_id, pkt->tries);
    if (!uart_controller || uart_controller->transmitData(pkt->buffer, pkt->len) != kIOReturnSuccess)
        DBG_LOG("Resending SEQ packet %d failed", pkt->seq_id);
    retransmit_timer->setTimeoutMS(SSH_ACK_TIMEOUT);
}

#pragma mark - Events

IOReturn SurfaceSerialHubDriver::registerHandlerGated(EventHandler *h, bool *exists) {
    *exists = false;
    EventHandler *e;
    qe_foreach_element(e, &event_handler_lists[h->tc], entry) {
        if (e->client == h->client && (e->target_iid == h->target_iid || e->target_iid == 0 || h->target_iid == 0))
            *exists = true;
    }
    if (!*exists)
        enqueue(&event_handler_lists[h->tc], &h->entry);
    return kIOReturnSuccess;
}

IOReturn SurfaceSerialHubDriver::unregisterHandlerGated(EventHandler *key, EventHandler **removed, bool *still_used) {
    *removed = nullptr;
    *still_used = false;
    EventHandler *h;
    qe_foreach_element_safe(h, &event_handler_lists[key->tc], entry) {
        if (h->client == key->client && (h->target_iid == key->target_iid || key->target_iid == 0)) {
            remqueue(&h->entry);
            *removed = h;
            break;
        }
    }
    // SAM keeps one registration per event, only disable it when the last user is gone
    if (*removed) {
        qe_foreach_element(h, &event_handler_lists[key->tc], entry) {
            if (h->type == (*removed)->type && h->target_iid == (*removed)->target_iid && h->reg_tid == (*removed)->reg_tid)
                *still_used = true;
        }
    }
    return kIOReturnSuccess;
}

IOReturn SurfaceSerialHubDriver::registerEvent(SurfaceSerialHubClient *client, SurfaceSerialEventRegistryType type, UInt8 tc, UInt8 iid, bool sequenced, UInt8 reg_tid) {
    if (!client || type >= SurfaceSerialEventTypeCount || tc == 0 || tc >= SSH_REQID_MIN)
        return kIOReturnInvalid;

    EventHandler *h = new EventHandler;
    if (!h)
        return kIOReturnNoMemory;
    h->type = type;
    h->tc = tc;
    h->target_iid = iid;
    h->reg_tid = reg_tid;
    h->sequenced = sequenced;
    h->client = client;

    // Add the handler first so that no event is lost right after enabling it
    bool exists = false;
    IOReturn ret = command_gate->runAction(OSMemberFunctionCast(IOCommandGate::Action, this, &SurfaceSerialHubDriver::registerHandlerGated), h, &exists);
    if (ret != kIOReturnSuccess || exists) {
        if (exists)
            LOG("Event already registered!");
        delete h;
        return ret != kIOReturnSuccess ? ret : kIOReturnAborted;
    }

    ret = sendEventCommand(type, reg_tid, tc, iid, sequenced, true);
    if (ret != kIOReturnSuccess) {
        EventHandler *removed = nullptr;
        bool still_used = false;
        command_gate->runAction(OSMemberFunctionCast(IOCommandGate::Action, this, &SurfaceSerialHubDriver::unregisterHandlerGated), h, &removed, &still_used);
        if (removed)
            delete removed;
        return ret;
    }
    return kIOReturnSuccess;
}

void SurfaceSerialHubDriver::unregisterEvent(SurfaceSerialHubClient *client, SurfaceSerialEventRegistryType type, UInt8 tc, UInt8 iid) {
    if (!client || type >= SurfaceSerialEventTypeCount || tc == 0 || tc >= SSH_REQID_MIN)
        return;

    EventHandler key = {};
    key.client = client;
    key.tc = tc;
    key.target_iid = iid;
    EventHandler *removed = nullptr;
    bool still_used = false;
    command_gate->runAction(OSMemberFunctionCast(IOCommandGate::Action, this, &SurfaceSerialHubDriver::unregisterHandlerGated), &key, &removed, &still_used);
    if (removed) {
        // Requests fail once we are stopping, a registration SAM keeps only sends events nobody handles
        if (!still_used && !stopping)
            sendEventCommand(removed->type, removed->reg_tid, tc, removed->target_iid, removed->sequenced, false);
        delete removed;
    }
}

IOReturn SurfaceSerialHubDriver::sendEventCommand(SurfaceSerialEventRegistryType type, UInt8 reg_tid, UInt8 tc, UInt8 iid, bool sequenced, bool enable) {
    SurfaceSerialEventData payload;
    payload.target_category = tc;
    payload.instance_id = iid;
    payload.request_id = tc;
    payload.flags = sequenced ? SSH_EVENT_FLAG_SEQUENCED : 0;

    // Like Linux, an empty response counts as success, a non-zero status byte as failure
    UInt8 ret = 0;
    UInt16 received = 0;
    UInt8 cid = enable ? event_conf[type].cid_enable : event_conf[type].cid_disable;
    UInt8 tid = reg_tid ? reg_tid : event_conf[type].target_id;
    IOReturn status = getResponse(event_conf[type].target_category, tid, 0, cid, reinterpret_cast<UInt8 *>(&payload), sizeof(SurfaceSerialEventData), true, &ret, 1, &received);
    if (status != kIOReturnSuccess || received > 1 || ret != 0) {
        LOG("Unexpected response from event-%sable request for tc %x, iid %x (status %x, ret %x)", enable ? "en" : "dis", tc, iid, status, ret);
        return kIOReturnError;
    }
    return kIOReturnSuccess;
}

void SurfaceSerialHubDriver::restoreEvents(IOTimerEventSource *sender) {
    /*
     * SAM may lose its event registrations while the system is asleep (e.g. after
     * hibernation), re-enable everything our clients registered. Like Linux'
     * ssam_notifier_restore_registered(), errors are only logged.
     */
    EventKey events[SSH_MAX_RESTORED_EVENTS];
    int count = 0;
    if (stopping)
        return;
    restoring = true;   // stop() waits for us, see beginStopGated()
    command_gate->runAction(OSMemberFunctionCast(IOCommandGate::Action, this, &SurfaceSerialHubDriver::collectEventsGated), events, &count);
    for (int i = 0; i < count && !stopping; i++)
        sendEventCommand(events[i].type, events[i].reg_tid, events[i].tc, events[i].iid, events[i].sequenced, true);
    restoring = false;
    command_gate->commandWakeup(&stopping);
}

IOReturn SurfaceSerialHubDriver::collectEventsGated(EventKey *events, int *count) {
    *count = 0;
    for (int tc = 1; tc < SSH_REQID_MIN; tc++) {
        EventHandler *h;
        qe_foreach_element(h, &event_handler_lists[tc], entry) {
            if (*count >= SSH_MAX_RESTORED_EVENTS)
                return kIOReturnNoSpace;
            events[*count].type = h->type;
            events[*count].tc = h->tc;
            events[*count].iid = h->target_iid;
            events[*count].reg_tid = h->reg_tid;
            events[*count].sequenced = h->sequenced;
            (*count)++;
        }
    }
    return kIOReturnSuccess;
}

#pragma mark - IOService

bool SurfaceSerialHubDriver::init(OSDictionary *properties) {
    if (!super::init(properties))
        return false;

    rx_fifo_lock = IOSimpleLockAlloc();
    rx_fifo = new UInt8[SSH_RX_FIFO_SIZE];
    rx_buf = new UInt8[SSH_RX_BUF_SIZE];
    if (!rx_fifo_lock || !rx_fifo || !rx_buf)
        return false;
    resetSeqHistory();
    memset(uart_resource_source, 0, sizeof(uart_resource_source));

    queue_head_init(tx_queue);
    queue_head_init(waiting_list);
    for (int i=0; i < SSH_REQID_MIN; i++)
        queue_head_init(event_handler_lists[i]);

    return true;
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

    LOG("Surface Serial Hub found!");
    return this;
}

bool SurfaceSerialHubDriver::start(IOService *provider) {
    OSDictionary *match;
    if (!super::start(provider))
        return false;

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

    retransmit_timer = IOTimerEventSource::timerEventSource(this, OSMemberFunctionCast(IOTimerEventSource::Action, this, &SurfaceSerialHubDriver::retransmitTimeout));
    if (!retransmit_timer) {
        LOG("Could not create retransmission timer!");
        goto exit;
    }
    work_loop->addEventSource(retransmit_timer);

    restore_timer = IOTimerEventSource::timerEventSource(this, OSMemberFunctionCast(IOTimerEventSource::Action, this, &SurfaceSerialHubDriver::restoreEvents));
    if (!restore_timer) {
        LOG("Could not create event restore timer!");
        goto exit;
    }
    work_loop->addEventSource(restore_timer);

    // Runs bringUp() on a thread call with the gate held, see uartPublished()
    bringup_timer = IOTimerEventSource::timerEventSource(this, OSMemberFunctionCast(IOTimerEventSource::Action, this, &SurfaceSerialHubDriver::bringUp));
    if (!bringup_timer) {
        LOG("Could not create bring-up timer!");
        goto exit;
    }
    work_loop->addEventSource(bringup_timer);

    uart_interrupt = IOInterruptEventSource::interruptEventSource(this, OSMemberFunctionCast(IOInterruptEventAction, this, &SurfaceSerialHubDriver::processReceivedBuffer));
    if (!uart_interrupt) {
        LOG("Could not create uart interrupt!");
        goto exit;
    }
    work_loop->addEventSource(uart_interrupt);
    uart_interrupt->enable();

    // Before the notifications: bring-up may start right away for a UART that is running
    registerService();

    /*
     * The UART controller may start after us. Instead of polling for it, SAM is brought up
     * when the UART named by ACPI is published; the handler also runs now if it is up.
     */
    match = serviceMatching("VoodooUARTController");
    if (match) {
        uart_notifier = addMatchingNotification(gIOFirstPublishNotification, match,
            OSMemberFunctionCast(IOServiceMatchingNotificationHandler, this, &SurfaceSerialHubDriver::uartPublished), this);
        match->release();
    }
    if (!uart_notifier) {
        LOG("Could not watch for the UART controller!");
        goto exit;
    }
    return true;

exit:
    releaseResources();
    return false;
}

bool SurfaceSerialHubDriver::uartPublished(void *refCon, IOService *service, IONotifier *notifier) {
    // Runs on the thread that published the UART: only pick it, bringUp() does the work
    VoodooUARTController *uart = service ? static_cast<VoodooUARTController *>(service->metaCast("VoodooUARTController")) : nullptr;
    if (!uart)
        return true;

    /*
     * Newer platforms expose several LPSS UARTs: take only the one named by the ResourceSource
     * of our UartSerialBusV2 descriptor. SAM's UART is always described in ACPI, so a UART
     * without an ACPI path is not it. Any UART is taken when the descriptor names none.
     */
    if (uart_resource_source[0] && !uart->matchesACPIPath(uart_resource_source)) {
        IOService *pci = uart->getProvider();
        OSString *path = pci ? OSDynamicCast(OSString, pci->getProperty("acpi-path")) : nullptr;
        LOG("UART %s (%s) is not %s, ignoring it", uart->getName(), path ? path->getCStringNoCopy() : "no ACPI path", uart_resource_source);
        return true;
    }
    command_gate->runAction(OSMemberFunctionCast(IOCommandGate::Action, this, &SurfaceSerialHubDriver::setUARTGated), uart);
    return true;
}

IOReturn SurfaceSerialHubDriver::setUARTGated(VoodooUARTController *uart) {
    if (uart_controller || stopping)
        return kIOReturnSuccess;
    uart->retain();
    uart_controller = uart;
    DBG_LOG("Got UART controller %s for %s", uart->getName(), uart_resource_source);
    bringup_timer->setTimeoutUS(1);
    return kIOReturnSuccess;
}

void SurfaceSerialHubDriver::bringUp(IOTimerEventSource *sender) {
    // Thread call with the gate held; requests below drop it while they wait for SAM
    UInt32 version = 0;
    UInt16 received = 0;
    if (stopping || sam_up || bringing_up || !uart_controller)
        return;
    bringing_up = true;
    loadCapabilities();

    if (uart_controller->requestConnect(this, OSMemberFunctionCast(VoodooUARTController::MessageHandler, this, &SurfaceSerialHubDriver::bufferReceived), baudrate, data_bits, stop_bits, parity, flow_control) != kIOReturnSuccess) {
        LOG("Failed to connect to UART controller!");
        goto exit;
    }

    // Like Linux' ssam_get_firmware_version(), the answer is exactly 4 bytes
    if (getResponse(SSH_TC_SAM, SSH_TID_PRIMARY, 0, SSH_CID_SAM_VERSION, nullptr, 0, true, reinterpret_cast<UInt8 *>(&version), sizeof(version), &received) != kIOReturnSuccess || received != sizeof(version)) {
        LOG("Failed to get SAM version! UART probably misconfigured!");
        uart_controller->logState();
        goto exit_connected;
    }
    LOG("SAM version %u.%u.%u", (version >> 24) & 0xff, (version >> 8) & 0xffff, version & 0xff);
    setProperty("SAM Version", version, 32);

    if (d3_closes_handle)
        notifySAM(SSH_CID_SAM_D0_ENTRY, "D0-entry");
    notifySAM(SSH_CID_SAM_DISPLAY_ON, "display-on");

    detectFeatures();

    if (stopping)
        goto exit_connected;

    PMinit();
    uart_controller->joinPMtree(this);
    registerPowerDriver(this, myIOPMPowerStates, kIOPMNumberPowerStates);
    pm_ready = true;
    sam_up = true;

    // Like Linux, the client devices are published as soon as SAM answers
    publishNubs();
    bringing_up = false;
    command_gate->commandWakeup(&stopping);     // beginStopGated() waits on it
    return;

exit_connected:
    uart_controller->requestDisconnect(this);
exit:
    // Nothing works without SAM. Stay attached so the log and IORegistry show why, and let
    // go of the UART so that it is tried again if it is published anew (e.g. after a reload).
    LOG("SAM is not usable");
    flushGated();       // no packet or retransmission may be left for the UART we drop
    OSSafeReleaseNULL(uart_controller);
    bringing_up = false;
    command_gate->commandWakeup(&stopping);     // beginStopGated() waits on it
}

IOReturn SurfaceSerialHubDriver::beginStopGated() {
    // The nubs are started by hand during bring-up, so IOKit does not serialise that with
    // our termination: let a running bring-up or event restore finish first.
    stopping = true;
    while (bringing_up || restoring)
        command_gate->commandSleep(&stopping, THREAD_UNINT);
    return kIOReturnSuccess;
}

IOReturn SurfaceSerialHubDriver::waitForBringUpGated() {
    // bringUp() wakes &stopping when it is done, its requests drop the gate while they wait
    while (bringing_up)
        command_gate->commandSleep(&stopping, THREAD_UNINT);
    return kIOReturnSuccess;
}

void SurfaceSerialHubDriver::stop(IOService *provider) {
    // remove() waits for a handler that is running right now
    if (uart_notifier) {
        uart_notifier->remove();
        uart_notifier = nullptr;
    }
    command_gate->runAction(OSMemberFunctionCast(IOCommandGate::Action, this, &SurfaceSerialHubDriver::beginStopGated));
    bringup_timer->cancelTimeout();
    restore_timer->cancelTimeout();
    if (sam_up && awake) {
        notifySAM(SSH_CID_SAM_DISPLAY_OFF, "display-off");
        if (d3_closes_handle)
            notifySAM(SSH_CID_SAM_D0_EXIT, "D0-exit");
    }
    // From here on requests fail at once instead of timing out and retrying
    setAwake(false);
    if (uart_controller)
        uart_controller->requestDisconnect(this);

    if (pm_ready)
        PMstop();
    releaseResources();
    super::stop(provider);
}

void SurfaceSerialHubDriver::free() {
    OSSafeReleaseNULL(command_gate);
    if (rx_fifo_lock) {
        IOSimpleLockFree(rx_fifo_lock);
        rx_fifo_lock = nullptr;
    }
    if (rx_fifo) {
        delete[] rx_fifo;
        rx_fifo = nullptr;
    }
    if (rx_buf) {
        delete[] rx_buf;
        rx_buf = nullptr;
    }
    super::free();
}

IOReturn SurfaceSerialHubDriver::flushGated() {
    // Drop queued packets and fail requests still waiting for a response
    if (tx_inflight) {
        retransmit_timer->cancelTimeout();
        if (tx_inflight->waiter) {
            tx_inflight->waiter->tx_failed = true;
            command_gate->commandWakeup(tx_inflight->waiter);
        }
        delete[] tx_inflight->buffer;
        delete tx_inflight;
        tx_inflight = nullptr;
    }
    Packet *pkt;
    qe_foreach_element_safe(pkt, &tx_queue, entry) {
        remqueue(&pkt->entry);
        if (pkt->waiter) {
            pkt->waiter->tx_failed = true;
            command_gate->commandWakeup(pkt->waiter);
        }
        delete[] pkt->buffer;
        delete pkt;
    }
    WaitingRequest *req;
    qe_foreach_element_safe(req, &waiting_list, entry) {
        remqueue(&req->entry);
        req->queued = false;
        releasePending();
        command_gate->commandWakeup(req);   // completed stays false
    }

    IOSimpleLockLock(rx_fifo_lock);
    rx_fifo_head = rx_fifo_count = 0;
    rx_fifo_overrun = false;
    IOSimpleLockUnlock(rx_fifo_lock);
    rx_len = 0;
    // SAM may restart its sequence numbering, e.g. after hibernation
    resetSeqHistory();

    return kIOReturnSuccess;
}

IOReturn SurfaceSerialHubDriver::setPowerState(unsigned long whichState, IOService *whatDevice) {
    if (whatDevice != this)
        return kIOReturnInvalid;
    if (whichState == 0) {
        // Bring-up publishes the nubs after registering with PM: sleeping now would fail their start
        command_gate->runAction(OSMemberFunctionCast(IOCommandGate::Action, this, &SurfaceSerialHubDriver::waitForBringUpGated));
        if (awake) {
            restore_timer->cancelTimeout();
            // Like Linux, D0 exit/entry only where _DSM says SAM closes its UART handle in D3
            notifySAM(SSH_CID_SAM_DISPLAY_OFF, "display-off");
            if (d3_closes_handle)
                notifySAM(SSH_CID_SAM_D0_EXIT, "D0-exit");
            setAwake(false);
            command_gate->runAction(OSMemberFunctionCast(IOCommandGate::Action, this, &SurfaceSerialHubDriver::flushGated));
            DBG_LOG("Going to sleep");
        }
    } else {
        if (!awake && !stopping) {
            // The state was flushed when going to sleep, nothing is queued while asleep
            setAwake(true);
            if (d3_closes_handle)
                notifySAM(SSH_CID_SAM_D0_ENTRY, "D0-entry");
            notifySAM(SSH_CID_SAM_DISPLAY_ON, "display-on");
            // Re-enabling the events may take a while if SAM is slow, keep it off the PM thread
            restore_timer->setTimeoutMS(1);
            DBG_LOG("Woke up");
        }
    }
    return kIOPMAckImplied;
}

void SurfaceSerialHubDriver::releaseResources() {
    if (uart_notifier) {
        uart_notifier->remove();
        uart_notifier = nullptr;
    }
    // Terminating also stops the drivers attached to the nubs and detaches them from us
    if (battery_nub) {
        battery_nub->terminate(kIOServiceSynchronous);
        OSSafeReleaseNULL(battery_nub);
    }
    if (hid_nub) {
        hid_nub->terminate(kIOServiceSynchronous);
        OSSafeReleaseNULL(hid_nub);
    }
    if (command_gate)
        command_gate->runAction(OSMemberFunctionCast(IOCommandGate::Action, this, &SurfaceSerialHubDriver::flushGated));
    EventHandler *h;
    for (int i=0; i < SSH_REQID_MIN; i++) {
        qe_foreach_element_safe(h, &event_handler_lists[i], entry) {
            remqueue(&h->entry);
            delete h;
        }
    }
    if (uart_interrupt) {
        uart_interrupt->disable();
        work_loop->removeEventSource(uart_interrupt);
        OSSafeReleaseNULL(uart_interrupt);
    }
    if (bringup_timer) {
        bringup_timer->cancelTimeout();
        bringup_timer->disable();
        work_loop->removeEventSource(bringup_timer);
        OSSafeReleaseNULL(bringup_timer);
    }
    if (restore_timer) {
        restore_timer->cancelTimeout();
        restore_timer->disable();
        work_loop->removeEventSource(restore_timer);
        OSSafeReleaseNULL(restore_timer);
    }
    if (retransmit_timer) {
        retransmit_timer->cancelTimeout();
        retransmit_timer->disable();
        work_loop->removeEventSource(retransmit_timer);
        OSSafeReleaseNULL(retransmit_timer);
    }
    /*
     * The gate itself is kept until free(): nubs and their clients may still call in from
     * threads IOKit does not serialise with termination. Once it is out of the work loop
     * runAction() fails with kIOReturnNotReady.
     */
    if (command_gate)
        work_loop->removeEventSource(command_gate);
    OSSafeReleaseNULL(work_loop);
    OSSafeReleaseNULL(uart_controller);
}

#pragma mark - Resources

IOReturn SurfaceSerialHubDriver::getDeviceResources() {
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

    if (!parser.found_uart) {
        LOG("No UART serial bus resource found");
        return kIOReturnNoResources;
    }

    baudrate = parser.uart_info.baudrate;
    data_bits = parser.uart_info.data_bits;
    stop_bits = parser.uart_info.stop_bits;
    parity = parser.uart_info.parity;
    flow_control = parser.uart_info.flow_control != 0;
    strlcpy(uart_resource_source, parser.serial_bus_source, sizeof(uart_resource_source));
    LOG("UART %s: %u baud, flow control %s", uart_resource_source, baudrate, flow_control ? "on" : "off");
    setProperty("UART ResourceSource", uart_resource_source);
    setProperty("UART Baudrate", baudrate, 32);

    /*
     * The GpioInt resource is SAM's wake-up line. Linux only enables it during suspend, as a
     * wake source, and its handler does nothing; macOS cannot use it to wake, so it is not used.
     */
    return kIOReturnSuccess;
}

void SurfaceSerialHubDriver::loadCapabilities() {
    /*
     * Like Linux' ssam_controller_caps_load_from_acpi(): _DSM function 8 tells whether SAM
     * closes the UART handle in D3, which decides whether it gets D0 exit/entry notifications.
     * Older models have no such _DSM; the default is no.
     */
    static const UInt8 ssh_dsm_uuid[16] = {0xe1, 0x83, 0xe3, 0xd5, 0x92, 0xd8, 0x76, 0x4a,
                                           0x89, 0xfc, 0xf6, 0xaa, 0xae, 0x7e, 0xd5, 0xb5};
    d3_closes_handle = false;
    UInt32 funcs = 0;
    for (UInt32 fn = 0; fn <= 8; fn += 8) {
        OSObject *params[4] = {
            OSData::withBytes(ssh_dsm_uuid, sizeof(ssh_dsm_uuid)),
            OSNumber::withNumber(0ULL, 32),
            OSNumber::withNumber(fn, 32),
            OSArray::withCapacity(1),
        };
        OSObject *result = nullptr;
        bool ok = params[0] && params[1] && params[2] && params[3] &&
                  acpi_device->evaluateObject("_DSM", &result, params, 4) == kIOReturnSuccess;
        for (int i = 0; i < 4; i++)
            OSSafeReleaseNULL(params[i]);
        if (ok && fn == 0) {
            if (OSData *mask = OSDynamicCast(OSData, result))
                memcpy(&funcs, mask->getBytesNoCopy(), min((UInt32)mask->getLength(), (UInt32)sizeof(funcs)));
            if (!(funcs & BIT(0)) || !(funcs & BIT(8))) {
                OSSafeReleaseNULL(result);
                break;
            }
        } else if (ok) {
            if (OSNumber *value = OSDynamicCast(OSNumber, result))
                d3_closes_handle = value->unsigned32BitValue() != 0;
        }
        OSSafeReleaseNULL(result);
        if (!ok)
            break;
    }
    setProperty("SAM D3 Closes Handle", d3_closes_handle);
}

void SurfaceSerialHubDriver::detectFeatures() {
    const char *model = nullptr;
    features = SAM_BAT | SAM_HID;   // unknown models: probe like before (the HID nub also tries the legacy keyboard)

    for (size_t i = 0; i < sizeof(surface_models) / sizeof(surface_models[0]); i++) {
        OSDictionary *match = nameMatching(surface_models[i].hub_id);
        if (!match)
            continue;
        IOService *hub = copyMatchingService(match);
        match->release();
        if (hub) {
            hub->release();
            model = surface_models[i].model;
            features = surface_models[i].features;
            known_model = true;
            setProperty("SAM Platform Hub", surface_models[i].hub_id);
            break;
        }
    }

    // Allow forcing the feature set for models not listed above
    OSNumber *override = OSDynamicCast(OSNumber, getProperty("SAMFeatures"));
    if (override)
        features = override->unsigned32BitValue();

    LOG("Model: %s, SAM features: 0x%x", model ? model : "unknown", features);
    setProperty("Surface Model", model ? model : "unknown");
    setProperty("SAM Features", features, 32);
}

void SurfaceSerialHubDriver::publishNubs() {
    // Part of bringUp(), with the gate held; the nubs' start() drops it while waiting for SAM
    if (stopping)
        return;

    /*
     * Keyboard and touchpad first: the battery nub probes the thermal sensors, and sensors
     * that SAM lists but never answers for cost a response timeout each. Only where SAM has a
     * keyboard, elsewhere its requests would just time out.
     */
    if (hasFeature(SurfaceSAMFeatureHIDKeyboard) || hasFeature(SurfaceSAMFeatureLegacyKeyboard)) {
        SurfaceHIDNub *hid = OSTypeAlloc(SurfaceHIDNub);
        if (!hid || !hid->init() || !hid->attach(this)) {
            LOG("Failed to init Surface HID nub!");
            OSSafeReleaseNULL(hid);
        } else if (!hid->start(this)) {
            LOG("Failed to start Surface HID nub, no SAM keyboard");
            hid->detach(this);
            OSSafeReleaseNULL(hid);
        } else
            DBG_LOG("Surface HID nub published!");
        hid_nub = hid;  // terminated in releaseResources() even if we are stopping now
    }

    if (stopping)
        return;
    SurfaceBatteryNub *battery = OSTypeAlloc(SurfaceBatteryNub);
    if (!battery || !battery->init() || !battery->attach(this)) {
        LOG("Failed to init Surface Battery nub!");
        OSSafeReleaseNULL(battery);
    } else if (!battery->start(this)) {
        LOG("Failed to start Surface Battery nub!");
        battery->detach(this);
        OSSafeReleaseNULL(battery);
    } else
        DBG_LOG("Surface Battery nub published!");
    battery_nub = battery;
}
