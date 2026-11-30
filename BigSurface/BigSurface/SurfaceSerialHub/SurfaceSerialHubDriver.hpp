//
//  SurfaceSerialHubDriver.hpp
//  SurfaceSerialHub
//
//  Created by Xavier on 2021/10/29.
//  Copyright © 2021 Xia Shangning. All rights reserved.
//

#ifndef SurfaceSerialHubDriver_hpp
#define SurfaceSerialHubDriver_hpp

#include <IOKit/acpi/IOACPIPlatformDevice.h>
#include <IOKit/IOLocks.h>

#include "../../../Dependencies/VoodooSerial/VoodooSerial/VoodooUART/VoodooUARTController.hpp"
#include "SerialProtocol.h"

enum SurfaceSerialEventRegistryType {
    SurfaceSerialEventHostManagedV1 = 0,    // SAM registry (TC 0x01, TID 0x01)
    SurfaceSerialEventHostManagedV2,        // REG registry (TC 0x21, TID of the device, default 0x02)
    SurfaceSerialEventHubManaged,           // KIP registry (TC 0x0e, TID 0x02)
    SurfaceSerialEventTypeCount
};

/*
 * Optional SAM functions, which depend on the model. Mirrors the device groups of
 * Linux drivers/platform/surface/surface_aggregator_registry.c, keyed by the ACPI
 * id of the SSAM platform hub (e.g. MSHW0250 for the Surface Laptop 4).
 */
enum SurfaceSAMFeature : UInt32 {
    SurfaceSAMFeatureBattery            = BIT(0),   // BAT/ADP via SAM (7th gen and later)
    SurfaceSAMFeaturePerformanceMode    = BIT(1),   // TMP platform profile
    SurfaceSAMFeatureFanProfile         = BIT(2),   // FAN profile follows the platform profile
    SurfaceSAMFeatureFanSpeed           = BIT(3),   // FAN rpm readout
    SurfaceSAMFeatureThermalSensors     = BIT(4),   // TMP sensor enumeration
    SurfaceSAMFeatureLegacyKeyboard     = BIT(5),   // KBD subsystem keyboard (Surface Laptop 1/2)
    SurfaceSAMFeatureHIDKeyboard        = BIT(6),   // HID subsystem keyboard (iid 1)
    SurfaceSAMFeatureHIDTouchpad        = BIT(7),   // HID subsystem touchpad (iid 3)
    SurfaceSAMFeatureHIDTarget1         = BIT(8),   // HID devices at TID 1 instead of 2 (Laptop Studio)
};

#define SSH_REQID_MIN           (SSH_TC_COUNT + 1)  // request ids below are reserved for events
#define SSH_SEQ_HISTORY         8                   // remembered sequence ids for retransmission detection
#define SSH_SEQ_INVALID         0xffff
#define SSH_MAX_RESTORED_EVENTS 32

#define SSH_RX_FIFO_SIZE        16384               // bytes buffered between UART and parser
#define SSH_RX_BUF_SIZE         4096                // largest message the parser accepts, Linux' SSH_PTL_RX_BUF_LEN

// Timeouts and limits of Linux' ssh_packet_layer.c and ssh_request_layer.c
#define SSH_ACK_TIMEOUT         1000                // ms until an un-ACKed packet is resent
#define SSH_MAX_PACKET_TRIES    3
#define SSH_RESPONSE_TIMEOUT    3000                // ms after the ACK until a request without response fails
#define SSH_MAX_PENDING         3                   // requests waiting for a response (or ACK) at a time
#define SSH_REQUEST_TRIES       3                   // attempts for a request that timed out
#define SSH_PACKET_TIMEOUT      ((SSH_MAX_PACKET_TRIES + 2) * SSH_ACK_TIMEOUT)  // backstop for the ACK, from the first send
#define SSH_TX_QUEUE_TIMEOUT    (SSH_MAX_PENDING * SSH_PACKET_TIMEOUT)          // backstop for waiting behind other packets

class EXPORT SurfaceSerialHubClient : public IOService {
    OSDeclareAbstractStructors(SurfaceSerialHubClient);

public:
    /*
     * This method is called when SSH receives corresponding registered events
     * it should NOT block the thread
     * the ACTUAL event handling codes should be done in device driver's own workloop thread
     */
    virtual void eventReceived(UInt8 tc, UInt8 tid, UInt8 iid, UInt8 cid, UInt8 *data_buffer, UInt16 length) = 0;
};

class SurfaceBatteryNub;
class SurfaceHIDNub;

class EXPORT SurfaceSerialHubDriver : public IOService {
    OSDeclareDefaultStructors(SurfaceSerialHubDriver);

public:
    /*
     * Send a command without waiting for its response.
     * Returns the request id, 0 on failure.
     */
    UInt16 sendCommand(UInt8 tc, UInt8 tid, UInt8 iid, UInt8 cid, UInt8 *payload, UInt16 payload_len, bool seq);

    /*
     * Send a command and wait for its response. The response is copied into buffer
     * (truncated to buffer_len); its actual length is returned in received_len if given.
     * A request that times out is sent again up to `tries` times in total, like Linux'
     * ssam_retry(); probes of things that may not exist can ask for a single try.
     * Must not be called from SurfaceSerialHubClient::eventReceived().
     */
    IOReturn getResponse(UInt8 tc, UInt8 tid, UInt8 iid, UInt8 cid, UInt8 *payload, UInt16 payload_len, bool seq, UInt8 *buffer, UInt16 buffer_len, UInt16 *received_len = nullptr, UInt8 tries = SSH_REQUEST_TRIES);

    /*
     * Enable the events of a target category/instance and deliver them to client.
     * sequenced: SAM sends them as sequenced frames that we ACK (Linux uses this for the
     * battery and hubs, not for HID input). reg_tid: target id of the REG registry, 0 for
     * the default.
     */
    IOReturn registerEvent(SurfaceSerialHubClient *client, SurfaceSerialEventRegistryType type, UInt8 tc, UInt8 iid, bool sequenced = true, UInt8 reg_tid = 0);

    void unregisterEvent(SurfaceSerialHubClient *client, SurfaceSerialEventRegistryType type, UInt8 tc, UInt8 iid);

    bool hasFeature(SurfaceSAMFeature feature) const { return (features & feature) != 0; }

    /* Whether the model was found in the model table, i.e. its features are known */
    bool isKnownModel() const { return known_model; }

    /* Target id of the SAM HID devices */
    UInt8 hidTargetID() const { return hasFeature(SurfaceSAMFeatureHIDTarget1) ? SSH_TID_PRIMARY : SSH_TID_SECONDARY; }

    bool init(OSDictionary* properties) override;

    IOService* probe(IOService* provider, SInt32* score) override;

    bool start(IOService* provider) override;

    void stop(IOService* provider) override;

    void free() override;

    IOReturn setPowerState(unsigned long whichState, IOService *whatDevice) override;

private:
    class CircleIDCounter {
    private:
        UInt16 min;
        UInt16 max;
        UInt16 id;
    public:
        CircleIDCounter(UInt16 _min, UInt16 _max){
            min = _min;
            max = _max;
            id = min-1;
        }

        UInt16 getID() {
            UInt16 ret = ++id;
            if (id == max)
                id = min-1;
            return ret;
        }
    };

    struct WaitingRequest;

    struct Packet {
        queue_entry entry;          // must stay the first member (queue_remove_first)
        UInt8*  buffer {nullptr};
        UInt16  len {0};
        UInt8   seq_id {0};
        UInt8   tries {0};
        WaitingRequest* waiter {nullptr};   // request waiting for the response, if any
    };

    struct Request {
        // in
        UInt8   tc, tid, iid, cid;
        UInt8*  payload;
        UInt16  payload_len;
        bool    seq;
        bool    wait;       // wait for the response
        bool    ack;        // without response: wait until the packet was ACKed
        bool    force;      // allowed while asleep (D0 entry/exit notifications)
        UInt8*  buffer;
        UInt16  buffer_len;
        // out
        UInt16  rqid;
        UInt16  received_len;
    };

    struct WaitingRequest {
        queue_entry entry;
        UInt16  rqid;
        UInt8*  buffer;
        UInt16  buffer_len;
        UInt16  received_len;
        bool    completed;
        bool    queued;
        bool    acked;          // the packet carrying the request was ACKed
        bool    tx_failed;      // ... or given up without ACK
        UInt64  deadline;
    };

    struct EventKey {
        SurfaceSerialEventRegistryType type;
        UInt8 tc;
        UInt8 iid;
        UInt8 reg_tid;
        bool sequenced;
    };

    struct EventHandler {
        queue_entry entry;
        SurfaceSerialEventRegistryType type;
        UInt8 tc;
        UInt8 target_iid;
        UInt8 reg_tid;
        bool sequenced;
        SurfaceSerialHubClient *client;
    };

    IOWorkLoop*             work_loop {nullptr};
    IOCommandGate*          command_gate {nullptr};
    IOTimerEventSource*     retransmit_timer {nullptr};
    IOTimerEventSource*     restore_timer {nullptr};
    IOTimerEventSource*     bringup_timer {nullptr};
    IONotifier*             uart_notifier {nullptr};
    IOInterruptEventSource* uart_interrupt {nullptr};
    IOACPIPlatformDevice*   acpi_device {nullptr};
    VoodooUARTController*   uart_controller {nullptr};
    SurfaceBatteryNub*      battery_nub {nullptr};
    SurfaceHIDNub*          hid_nub {nullptr};

    bool            awake {true};       // changed under rx_fifo_lock
    bool            bringing_up {false};
    bool            restoring {false};
    bool            sam_up {false};
    bool            pm_ready {false};
    bool            stopping {false};
    bool            d3_closes_handle {false};   // _DSM: send D0 exit/entry notifications
    UInt8           pending_requests {0};       // requests in waiting_list or waiting for their ACK
    UInt32          features {0};
    bool            known_model {false};

    // UART -> parser byte FIFO, filled on the UART work loop and drained on ours
    IOSimpleLock*   rx_fifo_lock {nullptr};
    UInt8*          rx_fifo {nullptr};
    UInt32          rx_fifo_head {0};
    UInt32          rx_fifo_count {0};
    bool            rx_fifo_overrun {false};

    // Parser state: bytes not consumed yet, always starting at a potential SYN
    UInt8*          rx_buf {nullptr};
    UInt16          rx_len {0};
    UInt16          rx_seq_history[SSH_SEQ_HISTORY];
    UInt8           rx_seq_history_pos {0};

    // Only one sequenced packet may wait for its ACK, the rest are queued (like Linux)
    queue_head_t    tx_queue;
    Packet*         tx_inflight {nullptr};

    queue_head_t    waiting_list;
    queue_head_t    event_handler_lists[SSH_REQID_MIN];

    CircleIDCounter seq_counter {CircleIDCounter(0x00, 0xff)};
    CircleIDCounter req_counter {CircleIDCounter(SSH_REQID_MIN, 0xffff)};

    UInt32  baudrate {0};
    UInt8   data_bits {0};
    UInt8   stop_bits {0};
    UInt8   parity {0};
    bool    flow_control {false};
    char    uart_resource_source[64];

    void bufferReceived(VoodooUARTController *sender, UInt8 *buffer, UInt16 length);

    void processReceivedBuffer(IOInterruptEventSource *sender, int count);

    void parseReceivedData();

    void processFrame(UInt8 *message, UInt16 length);

    void processCommand(UInt8 frame_type, UInt8 *payload, UInt16 length);

    void resetSeqHistory();

    bool isRetransmission(UInt8 seq_id);

    IOReturn sendControlFrame(UInt8 type, UInt8 seq_id);

    IOReturn submitRequestGated(Request *rq);

    void transmitNextPacket();

    void completeInflightPacket(bool acked);

    void detachWaiter(WaitingRequest *w);
    bool deadlinePassed(WaitingRequest *w);

    void retransmitTimeout(IOTimerEventSource *timer);

    IOReturn registerHandlerGated(EventHandler *h, bool *exists);

    IOReturn unregisterHandlerGated(EventHandler *key, EventHandler **removed, bool *still_used);

    IOReturn sendEventCommand(SurfaceSerialEventRegistryType type, UInt8 reg_tid, UInt8 tc, UInt8 iid, bool sequenced, bool enable);

    void restoreEvents(IOTimerEventSource *sender);

    void setAwake(bool state);

    IOReturn beginStopGated();

    IOReturn waitForBringUpGated();

    IOReturn collectEventsGated(EventKey *events, int *count);

    IOReturn notifySAM(UInt8 cid, const char *what);

    void publishNubs();

    bool uartPublished(void *refCon, IOService *service, IONotifier *notifier);

    IOReturn setUARTGated(VoodooUARTController *uart);

    void bringUp(IOTimerEventSource *sender);

    IOReturn getDeviceResources();

    void loadCapabilities();

    void releasePending();

    IOReturn waitForRequestSlot(Request *rq);

    void detectFeatures();

    IOReturn flushGated();

    void releaseResources();
};

#endif /* SurfaceSerialHubDriver_hpp */
