#include "video/nvenc_encoder.h"

#include <cstring>
#include <sstream>

namespace sidecar::video {

namespace {

std::string NvStatusStr(NVENCSTATUS st) {
    std::ostringstream oss;
    oss << "NVENCSTATUS(" << static_cast<int>(st) << ")";
    return oss.str();
}

double QpcMs(LARGE_INTEGER start, LARGE_INTEGER end, LARGE_INTEGER freq) {
    return static_cast<double>(end.QuadPart - start.QuadPart) * 1000.0 /
           static_cast<double>(freq.QuadPart);
}

}  // namespace

NvencEncoder::~NvencEncoder() {
    Shutdown();
}

void NvencEncoder::Shutdown() {
    if (encoder_ && api_.nvEncDestroyEncoder) {
        if (bitstream_buffer_ && api_.nvEncDestroyBitstreamBuffer) {
            api_.nvEncDestroyBitstreamBuffer(encoder_, bitstream_buffer_);
            bitstream_buffer_ = nullptr;
        }
        if (registered_resource_ && api_.nvEncUnregisterResource) {
            api_.nvEncUnregisterResource(encoder_, registered_resource_);
            registered_resource_ = nullptr;
        }
        api_.nvEncDestroyEncoder(encoder_);
        encoder_ = nullptr;
    }
    if (nvenc_dll_) {
        FreeLibrary(nvenc_dll_);
        nvenc_dll_ = nullptr;
    }
}

bool NvencEncoder::Initialize(
    ID3D11Device* d3d_device,
    ID3D11Texture2D* nv12_texture,
    const EncoderConfig& cfg,
    std::string& out_error) {
    Shutdown();
    cfg_ = cfg;

    nvenc_dll_ = LoadLibraryW(L"nvEncodeAPI64.dll");
    if (!nvenc_dll_) {
        out_error = "LoadLibraryW(nvEncodeAPI64.dll) failed.";
        return false;
    }

    using CreateInstanceFn = NVENCSTATUS(NVENCAPI*)(NV_ENCODE_API_FUNCTION_LIST*);
    auto create_instance = reinterpret_cast<CreateInstanceFn>(
        GetProcAddress(nvenc_dll_, "NvEncodeAPICreateInstance"));
    if (!create_instance) {
        out_error = "GetProcAddress(NvEncodeAPICreateInstance) failed.";
        return false;
    }

    std::memset(&api_, 0, sizeof(api_));
    api_.version = NV_ENCODE_API_FUNCTION_LIST_VER;
    NVENCSTATUS st = create_instance(&api_);
    if (st != NV_ENC_SUCCESS) {
        out_error = "NvEncodeAPICreateInstance failed: " + NvStatusStr(st);
        return false;
    }

    NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS session_params{};
    session_params.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
    session_params.device = d3d_device;
    session_params.deviceType = NV_ENC_DEVICE_TYPE_DIRECTX;
    session_params.apiVersion = NVENCAPI_VERSION;

    st = api_.nvEncOpenEncodeSessionEx(&session_params, &encoder_);
    if (st != NV_ENC_SUCCESS) {
        out_error = "nvEncOpenEncodeSessionEx failed: " + NvStatusStr(st);
        return false;
    }

    const GUID codec_guid =
        (cfg.codec == Codec::HEVC) ? NV_ENC_CODEC_HEVC_GUID : NV_ENC_CODEC_H264_GUID;
    const GUID preset_guid = NV_ENC_PRESET_P1_GUID;
    const NV_ENC_TUNING_INFO tuning = NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY;

    NV_ENC_PRESET_CONFIG preset_cfg{};
    preset_cfg.version = NV_ENC_PRESET_CONFIG_VER;
    preset_cfg.presetCfg.version = NV_ENC_CONFIG_VER;
    st = api_.nvEncGetEncodePresetConfigEx(encoder_, codec_guid, preset_guid, tuning, &preset_cfg);
    if (st != NV_ENC_SUCCESS) {
        out_error = "nvEncGetEncodePresetConfigEx failed: " + NvStatusStr(st);
        return false;
    }

    NV_ENC_CONFIG enc_cfg = preset_cfg.presetCfg;
    enc_cfg.version = NV_ENC_CONFIG_VER;
    enc_cfg.frameIntervalP = 1;  // Zero B-frames (I/P only -> zero reorder latency)
    enc_cfg.gopLength = cfg.intra_refresh ? NVENC_INFINITE_GOPLENGTH : (cfg.fps * 2);

    // Tight ultra-low-latency CBR VBV buffer (single-frame budget to prevent USB bufferbloat)
    enc_cfg.rcParams.rateControlMode = NV_ENC_PARAMS_RC_CBR;
    enc_cfg.rcParams.averageBitRate = cfg.bitrate_bps;
    enc_cfg.rcParams.maxBitRate = cfg.bitrate_bps;
    enc_cfg.rcParams.vbvBufferSize = (cfg.bitrate_bps / cfg.fps) * 2;
    enc_cfg.rcParams.vbvInitialDelay = enc_cfg.rcParams.vbvBufferSize;
    enc_cfg.rcParams.lowDelayKeyFrameScale = 1;
    enc_cfg.rcParams.zeroReorderDelay = 1;
    enc_cfg.rcParams.multiPass = NV_ENC_MULTI_PASS_DISABLED;

    if (cfg.codec == Codec::H264) {
        auto& h264 = enc_cfg.encodeCodecConfig.h264Config;
        h264.repeatSPSPPS = 1;
        h264.idrPeriod = enc_cfg.gopLength;
        h264.enableIntraRefresh = cfg.intra_refresh ? 1 : 0;
        h264.intraRefreshPeriod = cfg.fps * 2;
        h264.intraRefreshCnt = cfg.fps / 4;
        h264.sliceMode = 0;
        h264.sliceModeData = 0;
    } else {
        auto& hevc = enc_cfg.encodeCodecConfig.hevcConfig;
        hevc.repeatSPSPPS = 1;
        hevc.idrPeriod = enc_cfg.gopLength;
        hevc.enableIntraRefresh = cfg.intra_refresh ? 1 : 0;
        hevc.intraRefreshPeriod = cfg.fps * 2;
        hevc.intraRefreshCnt = cfg.fps / 4;
        hevc.sliceMode = 0;
        hevc.sliceModeData = 0;
    }

    NV_ENC_INITIALIZE_PARAMS init_params{};
    init_params.version = NV_ENC_INITIALIZE_PARAMS_VER;
    init_params.encodeGUID = codec_guid;
    init_params.presetGUID = preset_guid;
    init_params.tuningInfo = tuning;
    init_params.encodeWidth = cfg.width;
    init_params.encodeHeight = cfg.height;
    init_params.darWidth = cfg.width;
    init_params.darHeight = cfg.height;
    init_params.frameRateNum = cfg.fps;
    init_params.frameRateDen = 1;
    init_params.enablePTD = 1;
    init_params.enableEncodeAsync = 0;
    init_params.encodeConfig = &enc_cfg;

    st = api_.nvEncInitializeEncoder(encoder_, &init_params);
    if (st != NV_ENC_SUCCESS) {
        out_error = "nvEncInitializeEncoder failed: " + NvStatusStr(st);
        return false;
    }

    // Register the NV12 ID3D11Texture2D directly for zero-copy hardware encode
    NV_ENC_REGISTER_RESOURCE reg{};
    reg.version = NV_ENC_REGISTER_RESOURCE_VER;
    reg.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_DIRECTX;
    reg.resourceToRegister = nv12_texture;
    reg.width = cfg.width;
    reg.height = cfg.height;
    reg.bufferFormat = NV_ENC_BUFFER_FORMAT_NV12;
    reg.bufferUsage = NV_ENC_INPUT_IMAGE;

    st = api_.nvEncRegisterResource(encoder_, &reg);
    if (st != NV_ENC_SUCCESS) {
        out_error = "nvEncRegisterResource failed: " + NvStatusStr(st);
        return false;
    }
    registered_resource_ = reg.registeredResource;

    NV_ENC_CREATE_BITSTREAM_BUFFER bs{};
    bs.version = NV_ENC_CREATE_BITSTREAM_BUFFER_VER;
    st = api_.nvEncCreateBitstreamBuffer(encoder_, &bs);
    if (st != NV_ENC_SUCCESS) {
        out_error = "nvEncCreateBitstreamBuffer failed: " + NvStatusStr(st);
        return false;
    }
    bitstream_buffer_ = bs.bitstreamBuffer;

    return true;
}

bool NvencEncoder::EncodeCurrentTexture(
    uint32_t frame_index,
    bool force_idr,
    EncodedFrame& out_frame,
    std::string& out_error) {
    LARGE_INTEGER freq{}, t0{}, t1{};
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);

    NV_ENC_MAP_INPUT_RESOURCE map_res{};
    map_res.version = NV_ENC_MAP_INPUT_RESOURCE_VER;
    map_res.registeredResource = registered_resource_;
    NVENCSTATUS st = api_.nvEncMapInputResource(encoder_, &map_res);
    if (st != NV_ENC_SUCCESS) {
        out_error = "nvEncMapInputResource failed: " + NvStatusStr(st);
        return false;
    }

    NV_ENC_PIC_PARAMS pic{};
    pic.version = NV_ENC_PIC_PARAMS_VER;
    pic.inputWidth = cfg_.width;
    pic.inputHeight = cfg_.height;
    pic.inputPitch = cfg_.width;
    pic.inputBuffer = map_res.mappedResource;
    pic.outputBitstream = bitstream_buffer_;
    pic.bufferFmt = map_res.mappedBufferFmt;
    pic.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;
    pic.frameIdx = frame_index;
    pic.inputTimeStamp = frame_index;
    if (force_idr) {
        pic.encodePicFlags = NV_ENC_PIC_FLAG_FORCEIDR | NV_ENC_PIC_FLAG_OUTPUT_SPSPPS;
    }

    st = api_.nvEncEncodePicture(encoder_, &pic);
    if (st != NV_ENC_SUCCESS) {
        api_.nvEncUnmapInputResource(encoder_, map_res.mappedResource);
        out_error = "nvEncEncodePicture failed: " + NvStatusStr(st);
        return false;
    }

    NV_ENC_LOCK_BITSTREAM lock{};
    lock.version = NV_ENC_LOCK_BITSTREAM_VER;
    lock.outputBitstream = bitstream_buffer_;
    st = api_.nvEncLockBitstream(encoder_, &lock);
    if (st != NV_ENC_SUCCESS) {
        api_.nvEncUnmapInputResource(encoder_, map_res.mappedResource);
        out_error = "nvEncLockBitstream failed: " + NvStatusStr(st);
        return false;
    }

    out_frame.annexb_bytes.resize(lock.bitstreamSizeInBytes);
    if (lock.bitstreamSizeInBytes > 0) {
        std::memcpy(
            out_frame.annexb_bytes.data(),
            lock.bitstreamBufferPtr,
            lock.bitstreamSizeInBytes);
    }
    out_frame.is_idr = (lock.pictureType == NV_ENC_PIC_TYPE_IDR);
    out_frame.frame_idx = frame_index;

    api_.nvEncUnlockBitstream(encoder_, bitstream_buffer_);
    api_.nvEncUnmapInputResource(encoder_, map_res.mappedResource);

    QueryPerformanceCounter(&t1);
    out_frame.encode_ms = QpcMs(t0, t1, freq);
    return true;
}

}  // namespace sidecar::video
