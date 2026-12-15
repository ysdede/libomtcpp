// Per-frame metadata on the video send/receive path. PROTOCOL.md framing: a video
// record is FrameHeader + VideoExtHeader + payload + metadata, with
// FrameHeader.metadataLength counting the NUL-terminated XML INCLUDING its NUL, and
// dataLength covering the extended header, the payload and the metadata.
//
// Drives a real Sender over loopback TCP, reads the records with wire_peer.h (no
// mock of the channel or of the framer) and feeds the same records back through the
// libomtcpp receiver. Requires the real VMX codec, so it is registered under
// LIBOMTCPP_TEST_REAL_VMX and the stub codec is never involved.
#include "wire_peer.h"
#include "vmxcodec.h"
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

namespace {

constexpr int kWidth = 320;
constexpr int kHeight = 176;
constexpr size_t kExtHeader = omt::VideoExtHeader::SIZE;

int checks = 0;
int failures = 0;

void check(bool ok, const char* text) {
    ++checks;
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", text);
    if (!ok) ++failures;
}

void require(bool ok, const char* text) {
    if (!ok) {
        std::printf("FAIL %s\n", text);
        throw std::runtime_error(text);
    }
}

// Deterministic BGRA raster: identical input must produce identical payload bytes,
// which is what makes a metadata-less record usable as the payload oracle.
std::vector<uint8_t> raster() {
    std::vector<uint8_t> pixels(static_cast<size_t>(kWidth) * kHeight * 4);
    for (int y = 0; y < kHeight; ++y) {
        for (int x = 0; x < kWidth; ++x) {
            const size_t i = (static_cast<size_t>(y) * kWidth + static_cast<size_t>(x)) * 4;
            pixels[i] = static_cast<uint8_t>(x % 256);
            pixels[i + 1] = static_cast<uint8_t>(y);
            pixels[i + 2] = static_cast<uint8_t>((x + y) % 256);
            pixels[i + 3] = 128;
        }
    }
    return pixels;
}

// True when the peer socket has bytes waiting. Peeks (never consumes) under a short
// receive timeout, then restores WirePeer's 2 s timeout, so observing "nothing was
// written" costs milliseconds while a real record is still readable afterwards.
bool peerHasBytes(int fd, int milliseconds) {
#ifdef _WIN32
    DWORD timeout = static_cast<DWORD>(milliseconds);
#else
    timeval timeout{milliseconds / 1000, (milliseconds % 1000) * 1000};
#endif
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
    char byte = 0;
    const int n = recv(fd, &byte, 1, MSG_PEEK);
#ifdef _WIN32
    DWORD normal = 2000;
#else
    timeval normal{2, 0};
#endif
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&normal), sizeof(normal));
    return n > 0;
}

std::vector<uint8_t> terminated(const std::string& xml) {
    std::vector<uint8_t> bytes(xml.begin(), xml.end());
    bytes.push_back(0);
    return bytes;
}

// The compressed bytes of one record: everything after the extended header and
// before the metadata tail.
std::vector<uint8_t> payloadRegion(const std::vector<uint8_t>& body, size_t tail) {
    return std::vector<uint8_t>(body.begin() + static_cast<ptrdiff_t>(kExtHeader),
                                body.end() - static_cast<ptrdiff_t>(tail));
}

// A real-codec decoder owned by this file. VMX is LOSSY at the sender's profile (a
// BGRA round trip of the test raster differs from the source in ~137k of 225k bytes,
// measured), and the encoder is stateful (the same raster re-encodes 38 bytes longer),
// so neither the source pixels nor a previous encode may be used as the payload
// oracle. What IS provable is that the bytes before the tail are a COMPLETE
// compressed stream: they load and decode, while the same bytes minus their last 8
// are rejected (VMX_LoadFrom reports a truncated stream, yet tolerates trailing
// bytes). That pins the payload boundary to the metadata offset.
struct Decoder {
    VMX_INSTANCE* instance = nullptr;
    Decoder() : instance(VMX_Create({kWidth, kHeight}, VMX_PROFILE_DEFAULT, VMX_COLORSPACE_BT709)) {}
    ~Decoder() { if (instance) VMX_Destroy(instance); }
    Decoder(const Decoder&) = delete;
    Decoder& operator=(const Decoder&) = delete;
};

bool loads(std::vector<uint8_t>& bytes, size_t length) {
    Decoder decoder;
    return decoder.instance != nullptr &&
           VMX_LoadFrom(decoder.instance, bytes.data(), static_cast<int>(length)) == VMX_ERR_OK;
}

bool decodesFull(std::vector<uint8_t>& bytes) {
    Decoder decoder;
    if (!decoder.instance ||
        VMX_LoadFrom(decoder.instance, bytes.data(), static_cast<int>(bytes.size())) != VMX_ERR_OK)
        return false;
    std::vector<uint8_t> pixels(static_cast<size_t>(kWidth) * kHeight * 4);
    return VMX_DecodeBGRA(decoder.instance, pixels.data(), kWidth * 4) == VMX_ERR_OK;
}

bool decodesPreview(std::vector<uint8_t>& bytes, std::vector<uint8_t>& pixels) {
    Decoder decoder;
    if (!decoder.instance ||
        VMX_LoadFrom(decoder.instance, bytes.data(), static_cast<int>(bytes.size())) != VMX_ERR_OK)
        return false;
    pixels.assign(static_cast<size_t>(kWidth / 8) * (kHeight / 8) * 4, 0);
    return VMX_DecodePreviewBGRA(decoder.instance, pixels.data(), (kWidth / 8) * 4) == VMX_ERR_OK;
}

} // namespace

int main() try {
    omt::SenderConfig config;
    config.bindAddress = "127.0.0.1";
    config.portStart = 26520;
    config.portEnd = 26620;
    omt::Sender sender(config);
    require(sender.start(), "sender starts");

    WirePeer full(sender.port()), preview(sender.port());
    preview.command(omt::MetadataConstants::CHANNEL_PREVIEW_VIDEO_ON);
    full.command(omt::MetadataConstants::CHANNEL_SUBSCRIBE_VIDEO);
    preview.command(omt::MetadataConstants::CHANNEL_SUBSCRIBE_VIDEO);
    require(waitUntil([&] { return sender.videoSubscriberCount() == 2; }), "subscriptions processed");

    auto pixels = raster();
    omt::MediaFrame frame{};
    frame.data = pixels.data();
    frame.dataLength = static_cast<int>(pixels.size());
    frame.width = kWidth;
    frame.height = kHeight;
    frame.stride = kWidth * 4;
    frame.codec = omt::Codec::BGRA;
    frame.flags = omt::VideoFlags::Alpha;
    frame.colorSpace = 709;
    frame.frameRateN = 60000;
    frame.frameRateD = 1001;

    const std::string xml = "<Track id=\"7\" source=\"OmtOut\"><Field index=\"0\" /></Track>";
    const size_t xmlLength = xml.size() + 1;  // wire length includes the terminating NUL
    const auto xmlTail = terminated(xml);

    // (d) Baseline: the same raster with NO metadata. The record is the extended
    // header plus one complete compressed stream, and metadataLength stays 0.
    frame.timestamp = 5000;
    require(sender.send(frame) > 0, "metadata-less video encoded");
    omt::FrameHeader plainHeader{}, plainPreviewHeader{};
    auto plain = full.frame(2, plainHeader);
    auto plainPreview = preview.frame(2, plainPreviewHeader);
    require(plain.size() > kExtHeader && plainPreview.size() > kExtHeader, "baseline payload present");
    check(plainHeader.metadataLength == 0, "no metadata: wire metadataLength is 0");
    check(static_cast<size_t>(plainHeader.dataLength) == plain.size(),
          "no metadata: dataLength covers the extended header and payload only");
    check(plainPreviewHeader.metadataLength == 0, "no metadata: preview metadataLength is 0");
    auto plainPayload = payloadRegion(plain, 0);
    check(decodesFull(plainPayload), "no metadata: the payload region is a complete VMX stream");
    check(plainPayload.size() > 8 && !loads(plainPayload, plainPayload.size() - 8),
          "no metadata: the payload region's final bytes are required (truncation is rejected)");

    // (a) With metadata: the declared lengths account for the tail once, the tail is
    // the last metadataLength bytes, and the bytes before it are the whole compressed
    // stream (decodable, and rejected when its last 8 bytes are dropped).
    frame.metadata = xml.c_str();
    frame.metadataLength = static_cast<int>(xmlLength);
    frame.timestamp = 5001;
    require(sender.send(frame) > 0, "video with metadata encoded");
    omt::FrameHeader fh{}, ph{};
    auto body = full.frame(2, fh);
    auto previewBody = preview.frame(2, ph);
    check(static_cast<size_t>(fh.dataLength) == body.size(), "full record length matches the header dataLength");
    check(fh.metadataLength == xmlLength, "full header metadataLength is strlen + 1 (includes the NUL)");
    check(body.size() > kExtHeader + xmlLength &&
          std::equal(xmlTail.begin(), xmlTail.end(), body.end() - static_cast<ptrdiff_t>(xmlLength)),
          "full tail bytes equal the XML including its terminating NUL");
    auto fullPayload = payloadRegion(body, xmlLength);
    check(!fullPayload.empty() && decodesFull(fullPayload),
          "full payload region (before the tail) is a complete VMX stream");
    check(fullPayload.size() > 8 && !loads(fullPayload, fullPayload.size() - 8),
          "full payload region's final bytes are required (the tail is outside it)");

    // (b) The preview subscriber receives the same tail after a prefix of the full
    // payload produced by the SAME encode: the prefix relation and the identical
    // preview pixels pin both records' payload boundaries without comparing sends.
    check(static_cast<size_t>(ph.dataLength) == previewBody.size(),
          "preview record length matches the header dataLength");
    check(ph.metadataLength == xmlLength, "preview header metadataLength is strlen + 1");
    check(previewBody.size() > kExtHeader + xmlLength &&
          std::equal(xmlTail.begin(), xmlTail.end(), previewBody.end() - static_cast<ptrdiff_t>(xmlLength)),
          "preview tail bytes equal the XML including its terminating NUL");
    auto previewPayload = payloadRegion(previewBody, xmlLength);
    check(previewPayload.size() < fullPayload.size(), "preview payload region is shorter than the full payload");
    check(!previewPayload.empty() &&
          std::equal(previewPayload.begin(), previewPayload.end(), fullPayload.begin()),
          "preview payload region is the first previewLength bytes of the same send's full payload");
    std::vector<uint8_t> fullPreviewPixels, recordPreviewPixels;
    require(decodesPreview(fullPayload, fullPreviewPixels), "full payload region decodes as preview pixels");
    require(decodesPreview(previewPayload, recordPreviewPixels), "preview payload region decodes");
    check(fullPreviewPixels == recordPreviewPixels,
          "both records' payload regions decode to identical preview pixels from one encode");

    // A different tail on the next frame: the metadata is per frame, never reused.
    const std::string second = "<Track id=\"8\" />";
    const size_t secondLength = second.size() + 1;
    const auto secondTail = terminated(second);
    frame.metadata = second.c_str();
    frame.metadataLength = static_cast<int>(secondLength);
    frame.timestamp = 5002;
    require(sender.send(frame) > 0, "second metadata frame encoded");
    auto secondBody = full.frame(2, fh);
    auto secondPreview = preview.frame(2, ph);
    auto secondPayload = payloadRegion(secondBody, secondLength);
    auto secondPreviewPayload = payloadRegion(secondPreview, secondLength);
    check(fh.metadataLength == secondLength && secondBody.size() > kExtHeader + secondLength &&
          std::equal(secondTail.begin(), secondTail.end(),
                     secondBody.end() - static_cast<ptrdiff_t>(secondLength)),
          "the second frame carries its own tail (its XML, not the first frame's)");
    check(decodesFull(secondPayload), "the second frame's payload region is a complete VMX stream");
    check(ph.metadataLength == secondLength && !secondPreviewPayload.empty() &&
          std::equal(secondTail.begin(), secondTail.end(),
                     secondPreview.end() - static_cast<ptrdiff_t>(secondLength)) &&
          std::equal(secondPreviewPayload.begin(), secondPreviewPayload.end(), secondPayload.begin()),
          "preview copy of the second frame has its own tail and a prefix of its payload");

    // (c) Malformed metadata is rejected before encoding and writes nothing at all.
    const char unterminated[] = {'<', 'T', '/', '>'};
    frame.timestamp = 5003;
    frame.metadata = unterminated;
    frame.metadataLength = static_cast<int>(sizeof(unterminated));
    check(sender.send(frame) == 0, "metadata without a terminating NUL is rejected");
    check(!peerHasBytes(full.fd, 300), "rejected metadata writes nothing to the full subscriber");
    check(!peerHasBytes(preview.fd, 300), "rejected metadata writes nothing to the preview subscriber");

    frame.metadata = nullptr;
    frame.metadataLength = 5;
    check(sender.send(frame) == 0, "null metadata with a positive length is rejected");
    check(!peerHasBytes(full.fd, 300), "null metadata writes nothing to the peer");

    std::vector<char> oversized(65536, 'x');
    oversized.back() = '\0';
    frame.metadata = oversized.data();
    frame.metadataLength = static_cast<int>(oversized.size());
    check(sender.send(frame) == 0, "metadata above 65535 bytes is rejected");
    check(!peerHasBytes(full.fd, 300), "oversized metadata writes nothing to the peer");

    frame.metadataLength = -1;
    check(sender.send(frame) == 0, "negative metadata length is rejected");
    check(!peerHasBytes(full.fd, 300), "negative metadata length writes nothing to the peer");

    // The rejected sends must not have disturbed the encoder or the stream: a valid
    // frame still produces the same payload oracle plus its tail.
    frame.metadata = xml.c_str();
    frame.metadataLength = static_cast<int>(xmlLength);
    frame.timestamp = 5004;
    check(sender.send(frame) > 0, "valid frame after the rejections still encodes");
    auto recovered = full.frame(2, fh);
    auto recoveredPayload = payloadRegion(recovered, xmlLength);
    check(fh.metadataLength == xmlLength && recovered.size() > kExtHeader + xmlLength &&
          std::equal(xmlTail.begin(), xmlTail.end(), recovered.end() - static_cast<ptrdiff_t>(xmlLength)) &&
          decodesFull(recoveredPayload),
          "rejected frames leave the stream and the codec untouched");
    preview.frame(2, ph);  // drain the preview subscriber's copy

    // (e) The C API maps OMTMediaFrame::FrameMetadata/FrameMetadataLength onto the
    // same wire tail. The C sender's subscription is asynchronous, so a pump thread
    // keeps sending while this thread waits for the first video record.
    omt_send_t* handle = omt_send_create("metadata fixture", OMTQuality_Medium);
    require(handle != nullptr, "C API sender created");
    const int capiPort = omt_send_getport(handle);
    require(capiPort > 0, "C API sender exposes its port");
    WirePeer capiPeer(capiPort);
    capiPeer.command(omt::MetadataConstants::CHANNEL_SUBSCRIBE_VIDEO);
    OMTMediaFrame out{};
    out.Type = OMTFrameType_Video;
    out.Data = pixels.data();
    out.DataLength = static_cast<int>(pixels.size());
    out.Width = kWidth;
    out.Height = kHeight;
    out.Stride = kWidth * 4;
    out.Codec = OMTCodec_BGRA;
    out.Flags = OMTVideoFlags_Alpha;
    out.FrameRateN = 60000;
    out.FrameRateD = 1001;
    out.ColorSpace = OMTColorSpace_BT709;
    out.Timestamp = 6000;
    out.FrameMetadata = const_cast<char*>(xml.c_str());
    out.FrameMetadataLength = static_cast<int>(xmlLength);
    {
        std::atomic<bool> stop{false};
        std::thread pump([&] {
            while (!stop.load()) {
                omt_send(handle, &out);
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
        });
        omt::FrameHeader capiHeader{};
        const auto capiBody = capiPeer.frame(2, capiHeader);
        stop = true;
        pump.join();
        check(capiHeader.metadataLength == xmlLength,
              "C API FrameMetadataLength reaches the wire metadataLength");
        check(capiBody.size() > kExtHeader + xmlLength &&
              std::equal(xmlTail.begin(), xmlTail.end(), capiBody.end() - static_cast<ptrdiff_t>(xmlLength)),
              "C API FrameMetadata arrives as the record tail including its NUL");
    }
    omt_send_destroy(handle);

    // (f) Round trip through the libomtcpp receiver: the tail is split off the record
    // and exposed as FrameMetadata/FrameMetadataLength, not left in the payload.
    const int subscribersBefore = sender.videoSubscriberCount();
    std::unique_ptr<omt_receive_t, decltype(&omt_receive_destroy)> receiver(
        omt_receive_create(("omt://127.0.0.1:" + std::to_string(sender.port())).c_str(),
                           OMTFrameType_Video, OMTPreferredVideoFormat_BGRA, OMTReceiveFlags_None),
        omt_receive_destroy);
    require(receiver != nullptr, "libomtcpp receiver created");
    require(waitUntil([&] { return sender.videoSubscriberCount() == subscribersBefore + 1; }),
            "receiver subscribed to video");
    const std::string roundTrip = "<Track id=\"11\" /><Field index=\"1\" />";
    const auto roundTripTail = terminated(roundTrip);
    frame.metadata = roundTrip.c_str();
    frame.metadataLength = static_cast<int>(roundTripTail.size());
    OMTMediaFrame* received = nullptr;
    require(waitUntil([&] {
        sender.send(frame);
        received = omt_receive(receiver.get(), OMTFrameType_Video, 20);
        return received != nullptr;
    }), "receiver decodes a frame carrying metadata");
    check(received->FrameMetadataLength == static_cast<int>(roundTripTail.size()),
          "receiver FrameMetadataLength equals the sent length (including the NUL)");
    check(received->FrameMetadata != nullptr &&
          std::memcmp(received->FrameMetadata, roundTripTail.data(), roundTripTail.size()) == 0,
          "receiver FrameMetadata equals the sent XML including its NUL");

    const std::string secondRoundTrip = "<Track id=\"12\" />";
    const auto secondRoundTripTail = terminated(secondRoundTrip);
    frame.metadata = secondRoundTrip.c_str();
    frame.metadataLength = static_cast<int>(secondRoundTripTail.size());
    ++frame.timestamp;
    received = nullptr;
    require(waitUntil([&] {
        sender.send(frame);
        received = omt_receive(receiver.get(), OMTFrameType_Video, 20);
        return received != nullptr;
    }), "receiver decodes the second metadata frame");
    check(received->FrameMetadataLength == static_cast<int>(secondRoundTripTail.size()) &&
          std::memcmp(received->FrameMetadata, secondRoundTripTail.data(), secondRoundTripTail.size()) == 0,
          "receiver reports the current frame's metadata, not the previous one");

    std::printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
} catch (const std::exception& e) {
    std::fprintf(stderr, "FAIL video metadata: %s\n", e.what());
    return 1;
}
