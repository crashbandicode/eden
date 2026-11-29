// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <iomanip>
#include <limits>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <codecapi.h>
#include <icodecapi.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mftransform.h>
#include <windows.h>
#include <wrl/client.h>

#include "video_core/recording/annexb.h"
#include "video_core/recording/h264_encoder_mf.h"

namespace VideoCore::Recording {
namespace {
using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

std::string HResult(const char* operation, HRESULT hr) {
    std::ostringstream out;
    out << operation << " HRESULT=0x" << std::hex << std::setfill('0') << std::setw(8)
        << static_cast<std::uint32_t>(hr);
    return out.str();
}
std::string Utf8(const wchar_t* value) {
    if (!value) {
        return {};
    }
    const int size = WideCharToMultiByte(CP_UTF8, 0, value, -1, nullptr, 0, nullptr, nullptr);
    if (size <= 1) {
        return {};
    }
    std::string text(static_cast<std::size_t>(size), '\0');
    if (!WideCharToMultiByte(CP_UTF8, 0, value, -1, text.data(), size, nullptr, nullptr)) {
        return {};
    }
    text.pop_back();
    return text;
}
struct ActivationList {
    IMFActivate** values{};
    UINT32 count{};
    ~ActivationList() {
        for (UINT32 i = 0; i < count; ++i) {
            if (values[i]) {
                values[i]->Release();
            }
        }
        CoTaskMemFree(values);
    }
};
HRESULT Enumerate(bool hardware, ActivationList& list) {
    const MFT_REGISTER_TYPE_INFO input{MFMediaType_Video, MFVideoFormat_NV12};
    const MFT_REGISTER_TYPE_INFO output{MFMediaType_Video, MFVideoFormat_H264};
    const UINT32 flags =
        (hardware ? MFT_ENUM_FLAG_HARDWARE : MFT_ENUM_FLAG_SYNCMFT) | MFT_ENUM_FLAG_SORTANDFILTER;
    return MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, flags, &input, &output, &list.values, &list.count);
}
std::string FriendlyName(IMFActivate* activate) {
    wchar_t* value = nullptr;
    UINT32 length{};
    if (FAILED(activate->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &value, &length))) {
        return "H.264 encoder";
    }
    const auto result = Utf8(value);
    CoTaskMemFree(value);
    return result.empty() ? "H.264 encoder" : result;
}
struct Descriptor {
    UINT32 index{};
    bool hardware{};
    std::string friendly;
};

std::vector<u8> AsAnnexB(std::span<const u8> bytes) {
    if (!SplitAnnexB(bytes).empty()) {
        return {bytes.begin(), bytes.end()};
    }
    std::vector<u8> result;
    std::size_t pos = 0;
    while (pos + 4 <= bytes.size()) {
        const u32 length = (static_cast<u32>(bytes[pos]) << 24) |
                           (static_cast<u32>(bytes[pos + 1]) << 16) |
                           (static_cast<u32>(bytes[pos + 2]) << 8) | bytes[pos + 3];
        pos += 4;
        if (!length || length > bytes.size() - pos) {
            return {};
        }
        result.insert(result.end(), {0, 0, 0, 1});
        result.insert(result.end(), bytes.begin() + static_cast<std::ptrdiff_t>(pos),
                      bytes.begin() + static_cast<std::ptrdiff_t>(pos + length));
        pos += length;
    }
    return pos == bytes.size() ? result : std::vector<u8>{};
}
std::vector<u8> SequenceToAnnexB(std::span<const u8> data) {
    if (!SplitAnnexB(data).empty()) {
        return {data.begin(), data.end()};
    }
    if (data.size() < 7 || data[0] != 1) {
        return {};
    }
    std::vector<u8> result;
    std::size_t pos = 6;
    const auto append = [&](unsigned count, std::size_t& offset, std::vector<u8>& out) {
        for (unsigned i = 0; i < count; ++i) {
            if (offset + 2 > data.size()) {
                return false;
            }
            const auto size =
                static_cast<std::size_t>((static_cast<u16>(data[offset]) << 8) | data[offset + 1]);
            offset += 2;
            if (!size || size > data.size() - offset) {
                return false;
            }
            out.insert(out.end(), {0, 0, 0, 1});
            out.insert(out.end(), data.begin() + static_cast<std::ptrdiff_t>(offset),
                       data.begin() + static_cast<std::ptrdiff_t>(offset + size));
            offset += size;
        }
        return true;
    };
    if (!append(data[5] & 0x1f, pos, result) || pos >= data.size()) {
        return {};
    }
    const unsigned pps_count = data[pos++];
    return append(pps_count, pos, result) ? result : std::vector<u8>{};
}

class MfEncoder final : public H264Encoder {
public:
    explicit MfEncoder(Descriptor descriptor_) : descriptor(std::move(descriptor_)) {}
    ~MfEncoder() override {
        Cleanup();
    }
    std::string Name() const override {
        return "mf:" + descriptor.friendly + (descriptor.hardware ? " (hardware)" : " (software)");
    }
    bool IsHardware() const override {
        return descriptor.hardware;
    }
    bool Open(const EncoderConfig& config_, std::string& error) override;
    bool Encode(const Nv12Frame& frame, s64 pts_us, const PacketSink& sink,
                std::string& error) override;
    bool Finish(const PacketSink& sink, std::string& error) override;
    std::vector<u8> ParameterSets() const override {
        return parameter_sets;
    }

private:
    enum class Output { Produced, NeedInput, Error };
    void Cleanup();
    bool Fail(std::string& error, const char* what, HRESULT hr) {
        error = HResult(what, hr);
        return false;
    }
    bool OpenOnce(const EncoderConfig& config_, std::string& error);
    bool SetTypes(std::string& error);
    bool SetOutputProfile(UINT32 profile, HRESULT& result);
    void ConfigureCodec();
    void RefreshSequence();
    bool Renegotiate(std::string& error);
    bool MakeInput(const Nv12Frame& frame, s64 pts_us, ComPtr<IMFSample>& sample,
                   std::string& error);
    Output ReadOutput(const PacketSink& sink, std::string& error);
    bool PumpEvents(const PacketSink& sink, std::string& error);
    bool WaitCredit(const PacketSink& sink, std::string& error, Clock::time_point deadline);
    bool ProbeSystemMemory(std::string& error);
    Descriptor descriptor;
    EncoderConfig config;
    ComPtr<IMFTransform> transform;
    ComPtr<IMFMediaEventGenerator> events;
    std::vector<u8> parameter_sets;
    DWORD input_id{};
    DWORD output_id{};
    unsigned credits{};
    bool async{};
    bool drain_complete{};
    bool com_started{};
    bool mf_started{};
    bool probe_complete{};
};

void MfEncoder::Cleanup() {
    events.Reset();
    transform.Reset();
    parameter_sets.clear();
    credits = 0;
    async = false;
    drain_complete = false;
    if (mf_started) {
        MFShutdown();
        mf_started = false;
    }
    if (com_started) {
        CoUninitialize();
        com_started = false;
    }
}
bool MfEncoder::SetOutputProfile(UINT32 profile, HRESULT& result) {
    ComPtr<IMFMediaType> type;
    result = MFCreateMediaType(&type);
    if (FAILED(result)) {
        return false;
    }
    const u64 computed = static_cast<u64>(config.width) * config.height * config.fps * 13 / 100;
    const u64 bitrate =
        config.bitrate_kbps ? static_cast<u64>(config.bitrate_kbps) * 1000 : computed;
    if (!bitrate || bitrate > std::numeric_limits<UINT32>::max()) {
        result = E_INVALIDARG;
        return false;
    }
    if (FAILED(result = type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video)) ||
        FAILED(result = type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264)) ||
        FAILED(result =
                   MFSetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, config.width, config.height)) ||
        FAILED(result = MFSetAttributeRatio(type.Get(), MF_MT_FRAME_RATE, config.fps, 1)) ||
        FAILED(result = MFSetAttributeRatio(type.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1)) ||
        FAILED(result = type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive)) ||
        FAILED(result = type->SetUINT32(MF_MT_AVG_BITRATE, static_cast<UINT32>(bitrate))) ||
        FAILED(result = type->SetUINT32(MF_MT_MPEG2_PROFILE, profile))) {
        return false;
    }
    result = transform->SetOutputType(output_id, type.Get(), 0);
    return SUCCEEDED(result);
}
bool MfEncoder::SetTypes(std::string& error) {
    HRESULT hr{};
    if (!SetOutputProfile(eAVEncH264VProfile_High, hr) &&
        !SetOutputProfile(eAVEncH264VProfile_Main, hr)) {
        return Fail(error, "setting H.264 output type", hr);
    }
    ComPtr<IMFMediaType> input;
    if (FAILED(hr = MFCreateMediaType(&input)) ||
        FAILED(hr = input->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video)) ||
        FAILED(hr = input->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12)) ||
        FAILED(
            hr = MFSetAttributeSize(input.Get(), MF_MT_FRAME_SIZE, config.width, config.height)) ||
        FAILED(hr = MFSetAttributeRatio(input.Get(), MF_MT_FRAME_RATE, config.fps, 1)) ||
        FAILED(hr = MFSetAttributeRatio(input.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1)) ||
        FAILED(hr = input->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive))) {
        return Fail(error, "creating NV12 input type", hr);
    }
    input->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
    input->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
    input->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
    input->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
    hr = transform->SetInputType(input_id, input.Get(), 0);
    if (FAILED(hr)) {
        return Fail(error, "setting system-memory NV12 input type", hr);
    }
    RefreshSequence();
    return true;
}
void MfEncoder::ConfigureCodec() {
    ComPtr<ICodecAPI> api;
    if (FAILED(transform.As(&api))) {
        return;
    }
    VARIANT value{};
    value.vt = VT_BOOL;
    value.boolVal = VARIANT_TRUE;
    api->SetValue(&CODECAPI_AVLowLatencyMode, &value);
    value.vt = VT_UI4;
    value.ulVal = 0;
    api->SetValue(&CODECAPI_AVEncMPVDefaultBPictureCount, &value);
    value.ulVal = config.fps * 2;
    api->SetValue(&CODECAPI_AVEncMPVGOPSize, &value);
    value.ulVal = eAVEncCommonRateControlMode_CBR;
    api->SetValue(&CODECAPI_AVEncCommonRateControlMode, &value);
    const u64 computed = static_cast<u64>(config.width) * config.height * config.fps * 13 / 100;
    const u64 bitrate =
        config.bitrate_kbps ? static_cast<u64>(config.bitrate_kbps) * 1000 : computed;
    value.ulVal = static_cast<ULONG>(bitrate);
    api->SetValue(&CODECAPI_AVEncCommonMeanBitRate, &value);
}
void MfEncoder::RefreshSequence() {
    ComPtr<IMFMediaType> type;
    if (FAILED(transform->GetOutputCurrentType(output_id, &type))) {
        return;
    }
    UINT32 size{};
    if (FAILED(type->GetBlobSize(MF_MT_MPEG_SEQUENCE_HEADER, &size)) || !size) {
        return;
    }
    std::vector<u8> blob(size);
    if (FAILED(type->GetBlob(MF_MT_MPEG_SEQUENCE_HEADER, blob.data(), size, nullptr))) {
        return;
    }
    auto sequence = SequenceToAnnexB(blob);
    if (!sequence.empty()) {
        parameter_sets = std::move(sequence);
    }
}
bool MfEncoder::Renegotiate(std::string& error) {
    HRESULT hr = MF_E_NO_MORE_TYPES;
    for (DWORD i = 0;; ++i) {
        ComPtr<IMFMediaType> type;
        hr = transform->GetOutputAvailableType(output_id, i, &type);
        if (FAILED(hr)) {
            break;
        }
        GUID subtype{};
        if (SUCCEEDED(type->GetGUID(MF_MT_SUBTYPE, &subtype)) && subtype == MFVideoFormat_H264) {
            hr = transform->SetOutputType(output_id, type.Get(), 0);
            if (SUCCEEDED(hr)) {
                RefreshSequence();
                return true;
            }
        }
    }
    return Fail(error, "renegotiating H.264 output", hr);
}
bool MfEncoder::MakeInput(const Nv12Frame& frame, s64 pts_us, ComPtr<IMFSample>& sample,
                          std::string& error) {
    if (!frame.y || !frame.uv || frame.y_stride < config.width || frame.uv_stride < config.width ||
        pts_us > std::numeric_limits<s64>::max() / 10 ||
        pts_us < std::numeric_limits<s64>::min() / 10) {
        error = "invalid NV12 frame or timestamp";
        return false;
    }
    const u64 size64 = static_cast<u64>(config.width) * config.height * 3 / 2;
    if (size64 > std::numeric_limits<DWORD>::max()) {
        error = "NV12 frame is too large";
        return false;
    }
    const DWORD size = static_cast<DWORD>(size64);
    ComPtr<IMFMediaBuffer> buffer;
    HRESULT hr = MFCreateMemoryBuffer(size, &buffer);
    if (FAILED(hr)) {
        return Fail(error, "allocating input buffer", hr);
    }
    BYTE* dst = nullptr;
    DWORD capacity{};
    if (FAILED(hr = buffer->Lock(&dst, &capacity, nullptr))) {
        return Fail(error, "locking input buffer", hr);
    }
    if (capacity < size) {
        buffer->Unlock();
        error = "short input buffer";
        return false;
    }
    for (u32 row = 0; row < config.height; ++row) {
        std::memcpy(dst + static_cast<std::size_t>(row) * config.width,
                    frame.y + static_cast<std::size_t>(row) * frame.y_stride, config.width);
    }
    const std::size_t y_size = static_cast<std::size_t>(config.width) * config.height;
    for (u32 row = 0; row < config.height / 2; ++row) {
        std::memcpy(dst + y_size + static_cast<std::size_t>(row) * config.width,
                    frame.uv + static_cast<std::size_t>(row) * frame.uv_stride, config.width);
    }
    buffer->Unlock();
    if (FAILED(hr = buffer->SetCurrentLength(size)) || FAILED(hr = MFCreateSample(&sample)) ||
        FAILED(hr = sample->AddBuffer(buffer.Get())) ||
        FAILED(hr = sample->SetSampleTime(pts_us * 10)) ||
        FAILED(hr = sample->SetSampleDuration(10000000 / config.fps))) {
        return Fail(error, "creating input sample", hr);
    }
    return true;
}
MfEncoder::Output MfEncoder::ReadOutput(const PacketSink& sink, std::string& error) {
    for (int tries = 0; tries < 4; ++tries) {
        MFT_OUTPUT_STREAM_INFO info{};
        HRESULT hr = transform->GetOutputStreamInfo(output_id, &info);
        if (FAILED(hr)) {
            Fail(error, "querying output stream", hr);
            return Output::Error;
        }
        ComPtr<IMFSample> supplied;
        if (!(info.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES)) {
            const u64 max_size = std::max<u64>(
                info.cbSize, static_cast<u64>(config.width) * config.height * 2 + 65536);
            if (max_size > std::numeric_limits<DWORD>::max()) {
                error = "output buffer is too large";
                return Output::Error;
            }
            ComPtr<IMFMediaBuffer> buffer;
            if (FAILED(hr = MFCreateSample(&supplied)) ||
                FAILED(hr = MFCreateMemoryBuffer(static_cast<DWORD>(max_size), &buffer)) ||
                FAILED(hr = supplied->AddBuffer(buffer.Get()))) {
                Fail(error, "allocating output sample", hr);
                return Output::Error;
            }
        }
        MFT_OUTPUT_DATA_BUFFER output{};
        output.dwStreamID = output_id;
        output.pSample = supplied.Get();
        DWORD status{};
        hr = transform->ProcessOutput(0, 1, &output, &status);
        if (output.pEvents) {
            output.pEvents->Release();
        }
        ComPtr<IMFSample> provided;
        if (!supplied && output.pSample) {
            provided.Attach(output.pSample);
        }
        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
            return Output::NeedInput;
        }
        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            if (!Renegotiate(error)) {
                return Output::Error;
            }
            continue;
        }
        if (FAILED(hr)) {
            Fail(error, "processing encoder output", hr);
            return Output::Error;
        }
        IMFSample* sample = supplied ? supplied.Get() : provided.Get();
        if (!sample) {
            error = "encoder returned no output sample";
            return Output::Error;
        }
        ComPtr<IMFMediaBuffer> buffer;
        if (FAILED(hr = sample->ConvertToContiguousBuffer(&buffer))) {
            Fail(error, "reading encoder output", hr);
            return Output::Error;
        }
        BYTE* raw = nullptr;
        DWORD length{};
        if (FAILED(hr = buffer->Lock(&raw, nullptr, &length))) {
            Fail(error, "locking encoder output", hr);
            return Output::Error;
        }
        auto bytes = AsAnnexB(std::span<const u8>(raw, length));
        buffer->Unlock();
        if (bytes.empty()) {
            error = "encoder output is not Annex-B or length-prefixed H.264";
            return Output::Error;
        }
        LONGLONG time{};
        if (FAILED(hr = sample->GetSampleTime(&time))) {
            Fail(error, "reading output timestamp", hr);
            return Output::Error;
        }
        UINT32 clean{};
        bool key = SUCCEEDED(sample->GetUINT32(MFSampleExtension_CleanPoint, &clean)) && clean != 0;
        for (const auto& unit : SplitAnnexB(bytes)) {
            if (unit.type == 5) {
                key = true;
            }
        }
        if (key) {
            RefreshSequence();
            if (!parameter_sets.empty()) {
                bytes.insert(bytes.begin(), parameter_sets.begin(), parameter_sets.end());
            }
        }
        if (!sink(Packet{bytes, time / 10, key})) {
            error = "packet sink rejected encoder output";
            return Output::Error;
        }
        return Output::Produced;
    }
    error = "repeated encoder stream changes";
    return Output::Error;
}
bool MfEncoder::PumpEvents(const PacketSink& sink, std::string& error) {
    for (;;) {
        ComPtr<IMFMediaEvent> event;
        HRESULT hr = events->GetEvent(MF_EVENT_FLAG_NO_WAIT, &event);
        if (hr == MF_E_NO_EVENTS_AVAILABLE) {
            return true;
        }
        if (FAILED(hr)) {
            return Fail(error, "getting encoder event", hr);
        }
        HRESULT event_status{};
        if (FAILED(hr = event->GetStatus(&event_status))) {
            return Fail(error, "reading encoder event status", hr);
        }
        if (FAILED(event_status)) {
            return Fail(error, "encoder event", event_status);
        }
        MediaEventType type{};
        if (FAILED(hr = event->GetType(&type))) {
            return Fail(error, "reading encoder event type", hr);
        }
        if (type == METransformNeedInput) {
            ++credits;
        } else if (type == METransformHaveOutput) {
            if (ReadOutput(sink, error) == Output::Error) {
                return false;
            }
        } else if (type == METransformDrainComplete) {
            drain_complete = true;
        }
    }
}
bool MfEncoder::WaitCredit(const PacketSink& sink, std::string& error, Clock::time_point deadline) {
    while (!credits) {
        if (!PumpEvents(sink, error)) {
            return false;
        }
        if (credits) {
            break;
        }
        if (Clock::now() >= deadline) {
            error = "encoder stalled waiting for input credit";
            return false;
        }
        std::this_thread::sleep_for(2ms);
    }
    return true;
}
bool MfEncoder::ProbeSystemMemory(std::string& error) {
    const std::size_t pixels = static_cast<std::size_t>(config.width) * config.height;
    std::vector<u8> data(pixels + pixels / 2, 128);
    std::fill(data.begin(), data.begin() + static_cast<std::ptrdiff_t>(pixels),
              static_cast<u8>(16));
    Nv12Frame frame{data.data(), config.width, data.data() + pixels, config.width};
    ComPtr<IMFSample> sample;
    if (!MakeInput(frame, 0, sample, error)) {
        return false;
    }
    const PacketSink discard = [](const Packet&) { return true; };
    if (async && !WaitCredit(discard, error, Clock::now() + 2s)) {
        return false;
    }
    HRESULT hr = transform->ProcessInput(input_id, sample.Get(), 0);
    if (FAILED(hr)) {
        return Fail(error, "probing system-memory NV12 input", hr);
    }
    if (async) {
        --credits;
    }
    hr = transform->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
    if (FAILED(hr)) {
        return Fail(error, "flushing input probe", hr);
    }
    if (async) {
        for (;;) {
            ComPtr<IMFMediaEvent> event;
            if (events->GetEvent(MF_EVENT_FLAG_NO_WAIT, &event) != S_OK) {
                break;
            }
        }
        credits = 0;
    }
    hr = transform->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    if (FAILED(hr)) {
        return Fail(error, "restarting encoder after input probe", hr);
    }
    return true;
}
bool MfEncoder::Open(const EncoderConfig& config_, std::string& error) {
    if (OpenOnce(config_, error)) {
        return true;
    }
    Cleanup();
    return false;
}
bool MfEncoder::OpenOnce(const EncoderConfig& config_, std::string& error) {
    config = config_;
    if (!config.width || !config.height || !config.fps || config.width % 2 || config.height % 2) {
        error = "invalid encoder dimensions or fps";
        return false;
    }
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(hr)) {
        return Fail(error, "initializing COM", hr);
    }
    com_started = true;
    if (FAILED(hr = MFStartup(MF_VERSION))) {
        return Fail(error, "starting Media Foundation", hr);
    }
    mf_started = true;
    {
        ActivationList list;
        if (FAILED(hr = Enumerate(descriptor.hardware, list))) {
            return Fail(error, "enumerating encoder", hr);
        }
        if (descriptor.index >= list.count) {
            error = "encoder disappeared during enumeration";
            return false;
        }
        if (FAILED(hr = list.values[descriptor.index]->ActivateObject(IID_PPV_ARGS(&transform)))) {
            return Fail(error, "activating encoder", hr);
        }
    }
    ComPtr<IMFAttributes> attributes;
    UINT32 async_flag{};
    if (SUCCEEDED(transform->GetAttributes(&attributes)) &&
        SUCCEEDED(attributes->GetUINT32(MF_TRANSFORM_ASYNC, &async_flag)) && async_flag) {
        async = true;
        if (FAILED(hr = attributes->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE)) ||
            FAILED(hr = transform.As(&events))) {
            return Fail(error, "unlocking asynchronous encoder", hr);
        }
    }
    DWORD inputs{}, outputs{};
    if (FAILED(hr = transform->GetStreamCount(&inputs, &outputs)) || inputs != 1 || outputs != 1) {
        return Fail(error, "querying encoder streams", FAILED(hr) ? hr : E_UNEXPECTED);
    }
    hr = transform->GetStreamIDs(1, &input_id, 1, &output_id);
    if (hr == E_NOTIMPL) {
        input_id = output_id = 0;
    } else if (FAILED(hr)) {
        return Fail(error, "querying encoder stream IDs", hr);
    }
    ConfigureCodec();
    if (!SetTypes(error)) {
        return false;
    }
    if (FAILED(hr = transform->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0)) ||
        FAILED(hr = transform->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0))) {
        return Fail(error, "starting encoder stream", hr);
    }
    if (descriptor.hardware && !probe_complete) {
        if (!ProbeSystemMemory(error)) {
            return false;
        }
        probe_complete = true;
        attributes.Reset();
        Cleanup();
        return OpenOnce(config, error);
    }
    error.clear();
    return true;
}
bool MfEncoder::Encode(const Nv12Frame& frame, s64 pts_us, const PacketSink& sink,
                       std::string& error) {
    if (!transform) {
        error = "encoder is not open";
        return false;
    }
    ComPtr<IMFSample> sample;
    if (!MakeInput(frame, pts_us, sample, error)) {
        return false;
    }
    const auto deadline = Clock::now() + 2s;
    for (;;) {
        if (async && !WaitCredit(sink, error, deadline)) {
            return false;
        }
        const HRESULT hr = transform->ProcessInput(input_id, sample.Get(), 0);
        if (SUCCEEDED(hr)) {
            if (async) {
                --credits;
            }
            break;
        }
        if (hr != MF_E_NOTACCEPTING) {
            return Fail(error, "submitting encoder input", hr);
        }
        if (async) {
            credits = 0;
            if (!PumpEvents(sink, error)) {
                return false;
            }
        } else {
            while (true) {
                const auto result = ReadOutput(sink, error);
                if (result == Output::Error) {
                    return false;
                }
                if (result == Output::NeedInput) {
                    break;
                }
            }
        }
        if (Clock::now() >= deadline) {
            error = "encoder stalled while submitting input";
            return false;
        }
        std::this_thread::sleep_for(2ms);
    }
    if (async) {
        return PumpEvents(sink, error);
    }
    for (;;) {
        const auto result = ReadOutput(sink, error);
        if (result == Output::Error) {
            return false;
        }
        if (result == Output::NeedInput) {
            return true;
        }
    }
}
bool MfEncoder::Finish(const PacketSink& sink, std::string& error) {
    if (!transform) {
        error = "encoder is not open";
        return false;
    }
    HRESULT hr = transform->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
    if (FAILED(hr)) {
        return Fail(error, "draining encoder", hr);
    }
    const auto deadline = Clock::now() + 10s;
    if (async) {
        while (!drain_complete) {
            if (!PumpEvents(sink, error)) {
                return false;
            }
            if (Clock::now() >= deadline) {
                error = "encoder stalled while draining";
                return false;
            }
            if (!drain_complete) {
                std::this_thread::sleep_for(2ms);
            }
        }
        return true;
    }
    for (;;) {
        const auto result = ReadOutput(sink, error);
        if (result == Output::Error) {
            return false;
        }
        if (result == Output::NeedInput) {
            return true;
        }
        if (Clock::now() >= deadline) {
            error = "encoder stalled while draining";
            return false;
        }
    }
}
} // namespace

std::vector<std::unique_ptr<H264Encoder>> CreateMediaFoundationCandidates() {
    std::vector<std::unique_ptr<H264Encoder>> result;
    const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool uninitialize = SUCCEEDED(com);
    if (FAILED(com) && com != RPC_E_CHANGED_MODE) {
        return result;
    }
    const HRESULT started = MFStartup(MF_VERSION);
    if (SUCCEEDED(started)) {
        try {
            for (const bool hardware : {true, false}) {
                ActivationList list;
                if (FAILED(Enumerate(hardware, list))) {
                    continue;
                }
                if (hardware) {
                    for (UINT32 i = 0; i < list.count; ++i) {
                        result.push_back(std::make_unique<MfEncoder>(
                            Descriptor{i, true, FriendlyName(list.values[i])}));
                    }
                } else if (list.count) {
                    UINT32 selected = 0;
                    for (UINT32 i = 0; i < list.count; ++i) {
                        if (FriendlyName(list.values[i]).find("Microsoft") != std::string::npos) {
                            selected = i;
                            break;
                        }
                    }
                    result.push_back(std::make_unique<MfEncoder>(
                        Descriptor{selected, false, FriendlyName(list.values[selected])}));
                }
            }
        } catch (...) {
            result.clear();
        }
        MFShutdown();
    }
    if (uninitialize) {
        CoUninitialize();
    }
    return result;
}

} // namespace VideoCore::Recording
