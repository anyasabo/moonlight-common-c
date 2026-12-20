// Unit tests for the RTP video FEC queue (src/RtpVideoQueue.c).
//
// The queue is compiled into this test on its own. The functions that it calls
// in the control stream and the depacketizer are stubs here, so a test can feed
// packets and see each packet that the queue submits.

#include "Limelight-internal.h"

#include <rs.h>

#ifdef _MSC_VER
#include <crtdbg.h>
#endif
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Globals that Connection.c defines in the library
STREAM_CONFIGURATION StreamConfig;
static void testLog(const char* format, ...) {
    va_list va;
    va_start(va, format);
    vfprintf(stderr, format, va);
    va_end(va);
}
LiLogMessage LogMessageCb = testLog;

#define PACKET_SIZE 1024
#define DATA_OFFSET ((int)sizeof(RTP_PACKET) + 4)
#define RECEIVE_SIZE (PACKET_SIZE + MAX_RTP_HEADER_SIZE)
#define PAYLOAD_SIZE (PACKET_SIZE - (int)sizeof(NV_VIDEO_PACKET))
#define PACKET_LENGTH (DATA_OFFSET + PACKET_SIZE)
#define MAX_SHARDS 32

// State that the stubs record
static int submittedPackets;
static int lostFrameNotifications;
static int payloadMismatches;
static uint16_t expectedBaseSequenceNumber;
static uint8_t expectedPayloads[MAX_SHARDS][PAYLOAD_SIZE];

// If not -1, buildFrame() leaves FLAG_CONTAINS_PIC_DATA off this data shard.
// A recovery of that shard then fails the sanity checks of the queue.
static int shardWithoutPicData = -1;

// Stubs for VideoDepacketizer.c
void queueRtpPacket(PRTPV_QUEUE_ENTRY queueEntry) {
    PRTP_PACKET packet = queueEntry->packet;
    unsigned int index = U16(packet->sequenceNumber - expectedBaseSequenceNumber);

    if (index >= MAX_SHARDS ||
            memcmp((char*)packet + DATA_OFFSET + sizeof(NV_VIDEO_PACKET), expectedPayloads[index], PAYLOAD_SIZE) != 0) {
        payloadMismatches++;
    }

    submittedPackets++;
    free(packet);
}

void notifyFrameLost(unsigned int frameNumber, bool speculative) {
    (void)frameNumber;
    (void)speculative;
    lostFrameNotifications++;
}

// Stubs for ControlStream.c
void connectionSawFrame(uint32_t frameIndex) {
    (void)frameIndex;
}

void connectionSendFrameFecStatus(PSS_FRAME_FEC_STATUS fecStatus) {
    (void)fecStatus;
}

bool isReferenceFrameInvalidationEnabled(void) {
    return false;
}

// Stub for Platform.c. The queue uses 0 as "no time yet", so start above 0.
static uint64_t fakeTimeUs = 1000;
uint64_t PltGetMicroseconds(void) {
    return fakeTimeUs += 100;
}

// The shards of one FEC block, as the host sends them
typedef struct {
    uint8_t buffers[MAX_SHARDS][RECEIVE_SIZE];
    int dataShards;
    int parityShards;
} FEC_BLOCK;

// Builds one single-block frame with real Reed-Solomon parity. The host computes
// the parity first and then writes the RTP header and the FEC fields into each
// shard, so this does the same.
static void buildFrame(FEC_BLOCK* block, uint32_t frameIndex, uint16_t baseSequenceNumber,
                       int dataShards, int fecPercentage) {
    uint8_t* shards[MAX_SHARDS];
    int i;

    memset(block, 0, sizeof(*block));
    block->dataShards = dataShards;
    block->parityShards = (dataShards * fecPercentage + 99) / 100;

    for (i = 0; i < dataShards; i++) {
        PNV_VIDEO_PACKET nvPacket = (PNV_VIDEO_PACKET)&block->buffers[i][DATA_OFFSET];
        uint8_t* payload = (uint8_t*)(nvPacket + 1);
        int j;

        nvPacket->streamPacketIndex = LE32((uint32_t)i << 8);
        nvPacket->flags = (i == shardWithoutPicData) ? 0 : FLAG_CONTAINS_PIC_DATA;
        if (i == 0) {
            nvPacket->flags |= FLAG_SOF;
        }
        if (i == dataShards - 1) {
            nvPacket->flags |= FLAG_EOF;
        }

        for (j = 0; j < PAYLOAD_SIZE; j++) {
            payload[j] = (uint8_t)(frameIndex * 31 + i * 7 + j);
        }
        memcpy(expectedPayloads[i], payload, PAYLOAD_SIZE);
    }

    for (i = 0; i < dataShards + block->parityShards; i++) {
        shards[i] = block->buffers[i];
    }

    if (block->parityShards > 0) {
        reed_solomon* rs = reed_solomon_new(dataShards, block->parityShards);
        reed_solomon_encode(rs, shards, dataShards + block->parityShards, RECEIVE_SIZE);
        reed_solomon_release(rs);
    }

    for (i = 0; i < dataShards + block->parityShards; i++) {
        PRTP_PACKET rtp = (PRTP_PACKET)block->buffers[i];
        PNV_VIDEO_PACKET nvPacket = (PNV_VIDEO_PACKET)&block->buffers[i][DATA_OFFSET];

        // RTP fields are in host byte order here, because VideoStream.c converts them
        rtp->header = 0x80 | FLAG_EXTENSION;
        rtp->packetType = 0;
        rtp->sequenceNumber = U16(baseSequenceNumber + i);
        rtp->timestamp = frameIndex * 1500;
        rtp->ssrc = 0;

        nvPacket->frameIndex = LE32(frameIndex);
        nvPacket->multiFecBlocks = 0;
        nvPacket->fecInfo = LE32(((uint32_t)dataShards << 22) | ((uint32_t)i << 12) | ((uint32_t)fecPercentage << 4));
    }

    expectedBaseSequenceNumber = baseSequenceNumber;
}

// Sends one packet like VideoStream.c does. Returns the result of RtpvAddPacket().
static int sendBytes(PRTP_VIDEO_QUEUE queue, const uint8_t* bytes, int length) {
    char* buffer = malloc(RECEIVE_SIZE + sizeof(RTPV_QUEUE_ENTRY));
    int ret;

    if (buffer == NULL) {
        fprintf(stderr, "Out of memory\n");
        exit(1);
    }
    memcpy(buffer, bytes, length);

    ret = RtpvAddPacket(queue, (PRTP_PACKET)buffer, length, (PRTPV_QUEUE_ENTRY)&buffer[RECEIVE_SIZE]);
    if (ret != RTPF_RET_QUEUED) {
        free(buffer);
    }
    return ret;
}

static int sendShard(PRTP_VIDEO_QUEUE queue, FEC_BLOCK* block, int index) {
    return sendBytes(queue, block->buffers[index], PACKET_LENGTH);
}

static void resetTest(PRTP_VIDEO_QUEUE queue) {
    memset(&StreamConfig, 0, sizeof(StreamConfig));
    StreamConfig.packetSize = PACKET_SIZE;
    submittedPackets = 0;
    lostFrameNotifications = 0;
    payloadMismatches = 0;
    shardWithoutPicData = -1;
    RtpvInitializeQueue(queue);
}

static int failures;

#define EXPECT_EQ(actual, expected)                                         \
    do {                                                                    \
        long long a_ = (long long)(actual), e_ = (long long)(expected);     \
        if (a_ != e_) {                                                     \
            fprintf(stderr, "%s:%d: %s: expected %s == %lld, got %lld\n",  \
                    __FILE__, __LINE__, __func__, #actual, e_, a_);         \
            failures++;                                                     \
        }                                                                   \
    } while (0)

static FEC_BLOCK block;

// A lost data shard is recovered from parity, and the frame is complete.
static void testRecoversLostDataShard(void) {
    RTP_VIDEO_QUEUE queue;
    int i;

    resetTest(&queue);
    buildFrame(&block, 1, 100, 4, 50);
    EXPECT_EQ(block.parityShards, 2);

    for (i = 0; i < block.dataShards + block.parityShards; i++) {
        if (i != 1) {
            sendShard(&queue, &block, i);
        }
    }

    EXPECT_EQ(submittedPackets, 4);
    EXPECT_EQ(payloadMismatches, 0);
    EXPECT_EQ(lostFrameNotifications, 0);
    EXPECT_EQ(RtpvGetCurrentFrameNumber(&queue), 2);

    RtpvCleanupQueue(&queue);
}

// A recovered data shard counts in packetCountFecRecovered.
static void testStatsCountRecoveredShard(void) {
    RTP_VIDEO_QUEUE queue;
    RTP_VIDEO_STATS stats;
    int i;

    resetTest(&queue);
    buildFrame(&block, 1, 100, 4, 50);
    for (i = 0; i < block.dataShards + block.parityShards; i++) {
        if (i != 1) {
            sendShard(&queue, &block, i);
        }
    }

    RtpvGetStats(&queue, &stats);
    EXPECT_EQ(stats.packetCountFecRecovered, 1);
    EXPECT_EQ(stats.packetCountFecFailed, 0);
    EXPECT_EQ(stats.packetCountOOS, 0);
    EXPECT_EQ(stats.packetCountInvalid, 0);

    // These two count the shards that the FEC header announces, not the
    // received ones. The FEC overhead display of moonlight-qt PR #1550 reads
    // them, so this test keeps the meaning.
    EXPECT_EQ(stats.packetCountVideo, 4);
    EXPECT_EQ(stats.packetCountFec, 2);

    RtpvCleanupQueue(&queue);
}

// A recovered shard that fails the sanity checks is not counted as recovered,
// also when each later shard of the block runs the FEC decode again.
static void testStatsDoNotCountCorruptRecovery(void) {
    RTP_VIDEO_QUEUE queue;
    RTP_VIDEO_STATS stats;
    int i;

    resetTest(&queue);
    shardWithoutPicData = 2;
    buildFrame(&block, 1, 100, 6, 50);
    for (i = 0; i < block.dataShards + block.parityShards; i++) {
        if (i != 2) {
            sendShard(&queue, &block, i);
        }
    }
    EXPECT_EQ(submittedPackets, 0);

    RtpvGetStats(&queue, &stats);
    EXPECT_EQ(stats.packetCountFecRecovered, 0);

    RtpvCleanupQueue(&queue);
}

// A frame with no parity cannot use FEC, so a lost shard there is not an FEC
// failure.
static void testStatsDoNotCountFailureWithoutParity(void) {
    RTP_VIDEO_QUEUE queue;
    RTP_VIDEO_STATS stats;
    int i;

    resetTest(&queue);
    buildFrame(&block, 1, 100, 4, 0);
    EXPECT_EQ(block.parityShards, 0);
    sendShard(&queue, &block, 0);
    sendShard(&queue, &block, 1);

    buildFrame(&block, 2, 104, 4, 0);
    for (i = 0; i < block.dataShards; i++) {
        sendShard(&queue, &block, i);
    }
    EXPECT_EQ(submittedPackets, 4);

    RtpvGetStats(&queue, &stats);
    EXPECT_EQ(stats.packetCountFecFailed, 0);

    RtpvCleanupQueue(&queue);
}

// A block that does not get enough shards counts in packetCountFecFailed
// when the next frame starts.
static void testStatsCountFailedBlock(void) {
    RTP_VIDEO_QUEUE queue;
    RTP_VIDEO_STATS stats;
    int i;

    resetTest(&queue);
    buildFrame(&block, 1, 100, 4, 50);
    sendShard(&queue, &block, 0);
    sendShard(&queue, &block, 3);
    sendShard(&queue, &block, 4);
    EXPECT_EQ(submittedPackets, 0);

    // Debug builds (FEC_VALIDATION_MODE) need one more shard than the data
    // shards, so send one parity shard too.
    buildFrame(&block, 2, 106, 4, 50);
    for (i = 0; i <= block.dataShards; i++) {
        sendShard(&queue, &block, i);
    }
    EXPECT_EQ(submittedPackets, 4);

    RtpvGetStats(&queue, &stats);
    EXPECT_EQ(stats.packetCountFecFailed, 1);
    EXPECT_EQ(stats.packetCountFecRecovered, 0);

    RtpvCleanupQueue(&queue);
}

// A packet that arrives after a packet with a higher sequence number counts
// in packetCountOOS.
static void testStatsCountOutOfSequencePacket(void) {
    RTP_VIDEO_QUEUE queue;
    RTP_VIDEO_STATS stats;

    resetTest(&queue);
    buildFrame(&block, 1, 100, 4, 50);
    sendShard(&queue, &block, 0);
    sendShard(&queue, &block, 2);
    sendShard(&queue, &block, 1);
    sendShard(&queue, &block, 3);
    sendShard(&queue, &block, 4);
    EXPECT_EQ(submittedPackets, 4);
    EXPECT_EQ(payloadMismatches, 0);

    RtpvGetStats(&queue, &stats);
    EXPECT_EQ(stats.packetCountOOS, 1);
    EXPECT_EQ(stats.packetCountFecRecovered, 0);

    RtpvCleanupQueue(&queue);
}

// A packet that is too small for the video header counts in packetCountInvalid.
static void testStatsCountTooSmallPacket(void) {
    RTP_VIDEO_QUEUE queue;
    RTP_VIDEO_STATS stats;

    resetTest(&queue);
    buildFrame(&block, 1, 100, 4, 50);
    EXPECT_EQ(sendBytes(&queue, block.buffers[0], DATA_OFFSET + (int)sizeof(NV_VIDEO_PACKET) - 1), RTPF_RET_REJECTED);

    RtpvGetStats(&queue, &stats);
    EXPECT_EQ(stats.packetCountInvalid, 1);

    RtpvCleanupQueue(&queue);
}

int main(void) {
#ifdef _MSC_VER
    // Write failed asserts to stderr. The default is a dialog, which blocks CI.
    _CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_ASSERT, _CRTDBG_FILE_STDERR);
    _CrtSetReportMode(_CRT_ERROR, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_ERROR, _CRTDBG_FILE_STDERR);
#endif

    testRecoversLostDataShard();
    testStatsCountRecoveredShard();
    testStatsDoNotCountCorruptRecovery();
    testStatsCountFailedBlock();
    testStatsDoNotCountFailureWithoutParity();
    testStatsCountOutOfSequencePacket();
    testStatsCountTooSmallPacket();

    if (failures != 0) {
        fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }

    printf("All checks passed\n");
    return 0;
}
