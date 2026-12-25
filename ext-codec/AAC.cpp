/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#include "AAC.h"
#include "AACRtp.h"
#include "AACRtmp.h"
#include "Common/Parser.h"
#include "Extension/Factory.h"
#ifdef ENABLE_MP4
#include "mpeg4-aac.h"
#endif

using namespace std;
using namespace toolkit;

/*
 * AAC 编码插件
 *
 * 两种封装形态在 zl 内部互转：
 *   1) ADTS：每帧前带 7 字节自描述头（TS/HLS、裸 .aac 文件、部分 RTSP 设备），
 *   2) Raw + AudioSpecificConfig(ASC)：帧本身不带头，参数放在 extradata 里（RTMP/FLV、MP4、RTSP mpeg4-generic）。
 * zl 约定内部 AAC 帧一律带 ADTS 头（AACTrack::inputFrame 负责补头/分帧），
 * 输出到 RTMP/RTP 时编码器再剥掉 prefixSize() 的 ADTS 头。
 *
 * AudioSpecificConfig（ISO 14496-3 1.6.2.1，最常见的 2 字节形式）：
 *   | audioObjectType(5) | samplingFrequencyIndex(4) | channelConfiguration(4) | GASpecificConfig(3) |
 *   AOT=2 即 AAC-LC。ADTS 头里的 profile = AOT - 1（只有 2bit，所以 ADTS 只能表达 AOT 1~4）。
 *
 * 开启 ENABLE_MP4 时，ADTS/ASC 的互转交给 media-server 的 mpeg4-aac（支持更完整的 ASC，例如 SBR/PS 扩展），
 * 否则使用本文件里的简化实现（只处理 2 字节 ASC 的前 13 bit）。
 */
namespace mediakit{

#ifndef ENABLE_MP4
// samplingFrequencyIndex -> 采样率；13/14 保留，15 表示“显式 24bit 采样率”（简化实现不支持，查表得 0）
unsigned const samplingFrequencyTable[16] = { 96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000, 7350, 0, 0, 0 };

/*
 * ADTS 头位域（共 56 bit = 7 字节，protection_absent=1 时无 CRC）：
 *
 *  byte0     byte1         byte2                 byte3            byte4     byte5          byte6
 *  FFFFFFFF  FFFF I LL P   PP SSSS r C          CC o h c s LL      LLLLLLLL  LLL BBBBB      BBBBBB NN
 *  syncword(12)=0xFFF      profile(2)            channel(3)        aac_frame_length(13)     buffer_fullness(11)
 *  ID(1) layer(2) prot(1)  sf_index(4) private(1)                                           raw_blocks(2)
 *
 * 前 28 bit 是“固定头”（每帧相同），后 28 bit 是“可变头”（帧长等每帧不同）。
 * 注意 aac_frame_length 包含 7 字节头本身。
 */
class AdtsHeader {
public:
    unsigned int syncword = 0; // 12 bslbf 同步字The bit string ‘1111 1111 1111’，说明一个ADTS帧的开始
    unsigned int id; // 1 bslbf   MPEG 标示符, 设置为1
    unsigned int layer; // 2 uimsbf Indicates which layer is used. Set to ‘00’
    unsigned int protection_absent; // 1 bslbf  表示是否误码校验
    unsigned int profile; // 2 uimsbf  表示使用哪个级别的AAC，如01 Low Complexity(LC)--- AACLC
    unsigned int sf_index; // 4 uimsbf  表示使用的采样率下标
    unsigned int private_bit; // 1 bslbf
    unsigned int channel_configuration; // 3 uimsbf  表示声道数
    unsigned int original; // 1 bslbf
    unsigned int home; // 1 bslbf
    // 下面的为改变的参数即每一帧都不同  [AUTO-TRANSLATED:481aa349]
    // The following are the parameters that change in each frame
    unsigned int copyright_identification_bit; // 1 bslbf
    unsigned int copyright_identification_start; // 1 bslbf
    unsigned int aac_frame_length; // 13 bslbf  一个ADTS帧的长度包括ADTS头和raw data block
    unsigned int adts_buffer_fullness; // 11 bslbf     0x7FF 说明是码率可变的码流
    // no_raw_data_blocks_in_frame 表示ADTS帧中有number_of_raw_data_blocks_in_frame + 1个AAC原始帧.  [AUTO-TRANSLATED:3e975531]
    // no_raw_data_blocks_in_frame indicates that there are number_of_raw_data_blocks_in_frame + 1 AAC raw frames in the ADTS frame.
    // 所以说number_of_raw_data_blocks_in_frame == 0  [AUTO-TRANSLATED:1b8e9697]
    // So number_of_raw_data_blocks_in_frame == 0
    // 表示说ADTS帧中有一个AAC数据块并不是说没有。(一个AAC原始帧包含一段时间内1024个采样及相关数据)  [AUTO-TRANSLATED:4a09d783]
    // means that there is one AAC data block in the ADTS frame, not that there is none. (An AAC raw frame contains 1024 samples and related data over a period of time)
    unsigned int no_raw_data_blocks_in_frame; // 2 uimsfb
};

// 按上面的位域布局把 AdtsHeader 序列化成 7 字节（大端、MSB first）
static void dumpAdtsHeader(const AdtsHeader &hed, uint8_t *out) {
    out[0] = (hed.syncword >> 4 & 0xFF); // 8bit
    out[1] = (hed.syncword << 4 & 0xF0); // 4 bit
    out[1] |= (hed.id << 3 & 0x08); // 1 bit
    out[1] |= (hed.layer << 1 & 0x06); // 2bit
    out[1] |= (hed.protection_absent & 0x01); // 1 bit
    out[2] = (hed.profile << 6 & 0xC0); // 2 bit
    out[2] |= (hed.sf_index << 2 & 0x3C); // 4bit
    out[2] |= (hed.private_bit << 1 & 0x02); // 1 bit
    out[2] |= (hed.channel_configuration >> 2 & 0x03); // 1 bit
    out[3] = (hed.channel_configuration << 6 & 0xC0); // 2 bit
    out[3] |= (hed.original << 5 & 0x20); // 1 bit
    out[3] |= (hed.home << 4 & 0x10); // 1 bit
    out[3] |= (hed.copyright_identification_bit << 3 & 0x08); // 1 bit
    out[3] |= (hed.copyright_identification_start << 2 & 0x04); // 1 bit
    out[3] |= (hed.aac_frame_length >> 11 & 0x03); // 2 bit
    out[4] = (hed.aac_frame_length >> 3 & 0xFF); // 8 bit
    out[5] = (hed.aac_frame_length << 5 & 0xE0); // 3 bit
    out[5] |= (hed.adts_buffer_fullness >> 6 & 0x1F); // 5 bit
    out[6] = (hed.adts_buffer_fullness << 2 & 0xFC); // 6 bit
    out[6] |= (hed.no_raw_data_blocks_in_frame & 0x03); // 2 bit
}

/*
 * AudioSpecificConfig(2 字节) -> ADTS 固定头字段
 * 只取前 13 bit：AOT(5) + sf_index(4) + channel(4)，忽略 GASpecificConfig 以及后续扩展（SBR/PS 等）。
 * 帧长字段先填 7（只有头），由调用方 dumpAacConfig 按实际负载长度改写。
 */
static bool parseAacConfig(const string &config, AdtsHeader &adts) {
    if (config.size() < 2) {
        return false;
    }
    uint8_t cfg1 = config[0];
    uint8_t cfg2 = config[1];

    int audioObjectType;
    int sampling_frequency_index;
    int channel_configuration;

    audioObjectType = cfg1 >> 3;                                          // 高 5 bit
    sampling_frequency_index = ((cfg1 & 0x07) << 1) | (cfg2 >> 7);        // 跨字节的 4 bit
    channel_configuration = (cfg2 & 0x7F) >> 3;                           // 接下来的 4 bit

    adts.syncword = 0x0FFF;
    adts.id = 0;                 // 0 = MPEG-4（1 = MPEG-2），对解码无实质影响
    adts.layer = 0;
    adts.protection_absent = 1;  // 不带 CRC，因此头长固定 7 字节
    adts.profile = audioObjectType - 1;  // ADTS profile = AOT - 1（AOT>4 时会被 2bit 截断，简化实现不处理）
    adts.sf_index = sampling_frequency_index;
    adts.private_bit = 0;
    adts.channel_configuration = channel_configuration;
    adts.original = 0;
    adts.home = 0;
    adts.copyright_identification_bit = 0;
    adts.copyright_identification_start = 0;
    adts.aac_frame_length = 7;
    adts.adts_buffer_fullness = 2047;  // 0x7FF：VBR 码流
    adts.no_raw_data_blocks_in_frame = 0;
    return true;
}
#endif// ENABLE_MP4

/*
 * 从 ADTS 头读取 aac_frame_length（含 7 字节头），用于把一段连续 ADTS 流切成单帧。
 * 返回 -1 表示数据不足 7 字节或同步字不对。
 */
int getAacFrameLength(const uint8_t *data, size_t bytes) {
    uint16_t len;
    if (bytes < 7) return -1;
    if (0xFF != data[0] || 0xF0 != (data[1] & 0xF0)) {
        return -1;
    }
    // 13 bit 帧长：byte3 低 2 bit + byte4 全部 8 bit + byte5 高 3 bit
    len =((uint16_t) (data[3] & 0x03) << 11) | ((uint16_t) data[4] << 3) | ((uint16_t) (data[5] >> 5) & 0x07);
    return len;
}

/*
 * ADTS 头 -> AudioSpecificConfig
 * 用于只有 ADTS 流、没有 extradata 的场景（如 TS/裸 aac 推流），从首帧头部反推 ASC，
 * 之后 RTMP/MP4/SDP 才能输出正确的 config。
 * 简化实现要求 hex 至少有 4 字节（调用方传的是 7 字节 ADTS 头，函数内未校验 length）。
 */
string makeAacConfig(const uint8_t *hex, size_t length){
#ifndef ENABLE_MP4
    if (!(hex[0] == 0xFF && (hex[1] & 0xF0) == 0xF0)) {
        return "";
    }
    // Get and check the 'profile':
    unsigned char profile = (hex[2] & 0xC0) >> 6; // 2 bits
    // profile 3 对应 AOT 4（AAC-LTP），这里视为不支持
    if (profile == 3) {
        return "";
    }

    // Get and check the 'sampling_frequency_index':
    unsigned char sampling_frequency_index = (hex[2] & 0x3C) >> 2; // 4 bits
    if (samplingFrequencyTable[sampling_frequency_index] == 0) {
        return "";
    }

    // Get and check the 'channel_configuration':
    unsigned char channel_configuration = ((hex[2] & 0x01) << 2) | ((hex[3] & 0xC0) >> 6); // 3 bits
    unsigned char audioSpecificConfig[2];
    unsigned char const audioObjectType = profile + 1;
    // 按 AOT(5) | sf_index(4) | channel(4) | 000 拼回 2 字节 ASC
    audioSpecificConfig[0] = (audioObjectType << 3) | (sampling_frequency_index >> 1);
    audioSpecificConfig[1] = (sampling_frequency_index << 7) | (channel_configuration << 3);
    return string((char *)audioSpecificConfig,2);
#else
    struct mpeg4_aac_t aac;
    memset(&aac, 0, sizeof(aac));
    if (mpeg4_aac_adts_load(hex, length, &aac) > 0) {
        char buf[32] = {0};
        int len = mpeg4_aac_audio_specific_config_save(&aac, (uint8_t *) buf, sizeof(buf));
        if (len > 0) {
            return string(buf, len);
        }
    }
    WarnL << "生成aac config失败, adts header:" << hexdump(hex, length);
    return "";
#endif
}

/*
 * AudioSpecificConfig + 裸帧长度 -> 7 字节 ADTS 头（写入 out），返回头长度；失败返回 <0（仅 MP4 实现）。
 * length 是“不含头”的 AAC raw 数据长度，ADTS 的 aac_frame_length = 7 + length。
 */
int dumpAacConfig(const string &config, size_t length, uint8_t *out, size_t out_size) {
#ifndef ENABLE_MP4
    AdtsHeader header;
    // 注意：返回值未检查，config 不足 2 字节时 header 字段未初始化；AACTrack 保证 _cfg>=2 字节
    parseAacConfig(config, header);
    header.aac_frame_length = (decltype(header.aac_frame_length))(ADTS_HEADER_LEN + length);
    dumpAdtsHeader(header, out);
    return ADTS_HEADER_LEN;
#else
    struct mpeg4_aac_t aac;
    memset(&aac, 0, sizeof(aac));
    int ret = mpeg4_aac_audio_specific_config_load((uint8_t *) config.data(), config.size(), &aac);
    if (ret > 0) {
        ret = mpeg4_aac_adts_save(&aac, length, out, out_size);
    }
    if (ret < 0) {
        WarnL << "生成adts头失败:" << ret << ", aac config:" << hexdump(config.data(), config.size());
    }
    assert((int)out_size >= ret);
    return ret;
#endif
}

// 从 AudioSpecificConfig 提取采样率与声道数（AACTrack::update 使用）
bool parseAacConfig(const string &config, int &samplerate, int &channels) {
#ifndef ENABLE_MP4
    AdtsHeader header;
    if (!parseAacConfig(config, header)) {
        return false;
    }
    samplerate = samplingFrequencyTable[header.sf_index];  // sf_index=15（显式采样率）时得到 0
    channels = header.channel_configuration;               // 0 表示声道配置在 PCE 中，这里不解析
    return true;
#else
    struct mpeg4_aac_t aac;
    memset(&aac, 0, sizeof(aac));
    int ret = mpeg4_aac_audio_specific_config_load((uint8_t *) config.data(), config.size(), &aac);
    if (ret > 0) {
        samplerate = aac.sampling_frequency;
        channels = aac.channels;
        return true;
    }
    WarnL << "获取aac采样率、声道数失败:" << hexdump(config.data(), config.size());
    return false;
#endif
}

////////////////////////////////////////////////////////////////////////////////////////////////////

/**
 * aac类型SDP
 * aac type SDP
 
 * [AUTO-TRANSLATED:c06f00b1]
 */
/*
 * RFC 3640 mpeg4-generic 的 SDP 描述：
 *   a=rtpmap:<pt> mpeg4-generic/<采样率>/<声道>      —— RTP 时钟 = 音频采样率
 *   a=fmtp: streamtype=5(音频) mode=AAC-hbr
 *           sizelength=13;indexlength=3;indexdeltalength=3  —— 每个 AU-header 16 bit = 13bit 长度 + 3bit 索引
 *           config=<ASC 十六进制>                    —— 接收端靠它初始化解码器（RTP 包里没有 ADTS 头）
 * AACRtpEncoder/Decoder 就是按 sizelength=13/indexlength=3 这组参数写死实现的。
 */
class AACSdp : public Sdp {
public:
    /**
     * 构造函数
     * @param aac_cfg aac两个字节的配置描述
     * @param payload_type rtp payload type
     * @param sample_rate 音频采样率
     * @param channels 通道数
     * @param bitrate 比特率
     * Constructor
     * @param aac_cfg aac two-byte configuration description
     * @param payload_type rtp payload type
     * @param sample_rate audio sampling rate
     * @param channels number of channels
     * @param bitrate bitrate
     
     * [AUTO-TRANSLATED:6fe1f3b2]
     */
    AACSdp(const string &aac_cfg, int payload_type, int sample_rate, int channels, int bitrate)
        : Sdp(sample_rate, payload_type) {
        _printer << "m=audio 0 RTP/AVP " << payload_type << "\r\n";
        if (bitrate) {
            _printer << "b=AS:" << bitrate << "\r\n";
        }
        _printer << "a=rtpmap:" << payload_type << " " << getCodecName(CodecAAC) << "/" << sample_rate << "/" << channels << "\r\n";

        string configStr;
        char buf[4] = { 0 };
        for (auto &ch : aac_cfg) {
            snprintf(buf, sizeof(buf), "%02X", (uint8_t)ch);
            configStr.append(buf);
        }
        _printer << "a=fmtp:" << payload_type << " streamtype=5;profile-level-id=1;mode=AAC-hbr;"
                 << "sizelength=13;indexlength=3;indexdeltalength=3;config=" << configStr << "\r\n";
    }

    string getSdp() const override { return _printer; }

private:
    _StrPrinter _printer;
};

////////////////////////////////////////////////////////////////////////////////////////////////////

AACTrack::AACTrack(const string &aac_cfg) {
    if (aac_cfg.size() < 2) {
        throw std::invalid_argument("adts配置必须最少2个字节");
    }
    _cfg = aac_cfg;
    update();
}

CodecId AACTrack::getCodecId() const {
    return CodecAAC;
}

bool AACTrack::ready() const {
    return !_cfg.empty();
}

int AACTrack::getAudioSampleRate() const {
    return _sampleRate;
}

int AACTrack::getAudioSampleBit() const {
    return _sampleBit;
}

int AACTrack::getAudioChannel() const {
    return _channel;
}

// 给裸 AAC 帧（如 RTMP/RTP 解出来的）补 7 字节 ADTS 头，生成一个拷贝帧；prefix_size=7，时间戳沿用原帧
static Frame::Ptr addADTSHeader(const Frame::Ptr &frame_in, const std::string &aac_config) {
    auto frame = FrameImp::create();
    frame->_codec_id = CodecAAC;
    // 生成adts头  [AUTO-TRANSLATED:c285b9b0]
    // Generate adts header
    char adts_header[32] = { 0 };
    auto size = dumpAacConfig(aac_config, frame_in->size(), (uint8_t *)adts_header, sizeof(adts_header));
    CHECK(size > 0, "Invalid adts config");
    frame->_prefix_size = size;
    frame->_dts = frame_in->dts();
    frame->_buffer.assign(adts_header, size);
    frame->_buffer.append(frame_in->data(), frame_in->size());
    frame->setIndex(frame_in->getIndex());
    return frame;
}

/*
 * AACTrack 入口：把各种来源的 AAC 数据规整为“单帧 + ADTS 头”后交给 AudioTrack 分发。
 *  - 无 ADTS 头（prefixSize==0）：必须已有 _cfg，补头后输入；
 *  - 有 ADTS 头：一个 Frame 可能包含多个 ADTS 帧（TS 的一个 PES 常含多帧），按 aac_frame_length 逐帧切分。
 *    切出来的子帧时间戳按每帧 1024 个采样推算：第 n 帧 dts = 原 dts + n*1024*1000/采样率 (ms)。
 */
bool AACTrack::inputFrame(const Frame::Ptr &frame) {
    if (!frame->prefixSize()) {
        CHECK(ready());
        return inputFrame_l(addADTSHeader(frame, _cfg));
    }

    bool ret = false;
    // 有adts头，尝试分帧  [AUTO-TRANSLATED:f691c4ce]
    // There is an adts header, try to frame
    int64_t dts = frame->dts();
    int64_t pts = frame->pts();
    // 已切出的采样数累计值；每次由它换算毫秒偏移，避免逐帧加整数毫秒带来的累积误差
    uint64_t samples = 0;

    auto ptr = frame->data();
    auto end = frame->data() + frame->size();
    while (ptr < end) {
        auto frame_len = getAacFrameLength((uint8_t *)ptr, end - ptr);
        if (frame_len < ADTS_HEADER_LEN) {
            // 同步字不对或剩余不足一个头：放弃剩余数据
            break;
        }
        if (frame_len == (int)frame->size()) {
            // 最常见情况：整个 Frame 恰好就是一个 ADTS 帧，直接透传，避免再包一层
            return inputFrame_l(frame);
        }
        // 子帧引用原 frame 的内存（FrameInternalBase 持有父帧，保证生命周期），不拷贝
        auto sub_frame = std::make_shared<FrameInternalBase<FrameFromPtr>>(frame, (char *)ptr, frame_len, dts, pts, ADTS_HEADER_LEN);
        ptr += frame_len;
        if (ptr > end) {
            WarnL << "invalid aac length in adts header: " << frame_len
                  << ", remain data size: " << end - (ptr - frame_len);
            break;
        }
        if (inputFrame_l(sub_frame)) {
            ret = true;
        }
        // 每个 AAC 帧 1024 个采样；第 n 帧偏移 = n*1024*1000/采样率（单次截断，误差 <1ms，不随帧数累积）
        // 采样率在首个子帧 inputFrame_l 后才可能就绪，为 0 时不推进时间戳，防止除零
        samples += 1024;
        auto sample_rate = getAudioSampleRate();
        if (sample_rate > 0) {
            auto offset = (int64_t)(samples * 1000 / sample_rate);
            dts = frame->dts() + offset;
            pts = frame->pts() + offset;
        }
    }
    return ret;
}

// 处理单个 ADTS 帧：若还没有 ASC 就从首帧 ADTS 头反推（此后 track 变为 ready），只含头的空帧被丢弃
bool AACTrack::inputFrame_l(const Frame::Ptr &frame) {
    if (_cfg.empty() && frame->prefixSize()) {
        // 未获取到aac_cfg信息，根据7个字节的adts头生成aac config  [AUTO-TRANSLATED:1b80f562]
        // Unable to get aac_cfg information, generate aac config based on the 7-byte adts header
        _cfg = makeAacConfig((uint8_t *)(frame->data()), frame->prefixSize());
        update();
    }

    if (frame->size() > frame->prefixSize()) {
        // 除adts头外，有实际负载  [AUTO-TRANSLATED:5b7c088e]
        // There is an actual payload besides the adts header
        return AudioTrack::inputFrame(frame);
    }
    return false;
}

toolkit::Buffer::Ptr AACTrack::getExtraData() const {
    CHECK(ready());
    return std::make_shared<BufferString>(_cfg);
}

void AACTrack::setExtraData(const uint8_t *data, size_t size) {
    CHECK(size >= 2);
    _cfg.assign((char *)data, size);
    update();
}

bool AACTrack::update() {
    return parseAacConfig(_cfg, _sampleRate, _channel);
}

Track::Ptr AACTrack::clone() const {
    return std::make_shared<AACTrack>(*this);
}

// getBitRate() >> 10 近似换算为 kbps，用于 b=AS
Sdp::Ptr AACTrack::getSdp(uint8_t payload_type) const {
    return std::make_shared<AACSdp>(getExtraData()->toString(), payload_type, getAudioSampleRate(), getAudioChannel(), getBitRate() >> 10);
}

namespace {

CodecId getCodec() {
    return CodecAAC;
}

// AAC 的参数以 ASC 为准，忽略外部传入的采样率/声道；创建空 track，等 extradata 或首个 ADTS 帧来填充
Track::Ptr getTrackByCodecId(int sample_rate, int channels, int sample_bit) {
    return std::make_shared<AACTrack>();
}

/*
 * 从 SDP fmtp 的 config=xxxx 解析 ASC。
 * 不足 4 个十六进制字符时左补 0；超过时完整保留（带 SBR/PS 显式扩展的长 ASC 不能截断，
 * 否则 HE-AAC 会退化成 AAC-LC 参数）；奇数长度时最后半个字节被忽略。
 * 非 ENABLE_MP4 的简化实现仍只解析前 13 bit，多出的字节原样作为 extradata 透传给 RTMP/MP4。
 */
Track::Ptr getTrackBySdp(const SdpTrack::Ptr &track) {
    string aac_cfg_str = findSubString(track->_fmtp.data(), "config=", ";");
    if (aac_cfg_str.empty()) {
        aac_cfg_str = findSubString(track->_fmtp.data(), "config=", nullptr);
    }
    if (aac_cfg_str.empty()) {
        // 如果sdp中获取不到aac config信息，那么在rtp也无法获取，那么忽略该Track  [AUTO-TRANSLATED:995bc20d]
        // If aac config information cannot be obtained from sdp, then it cannot be obtained from rtp either, so ignore this Track
        return nullptr;
    }
    while (aac_cfg_str.size() < 4) {
        aac_cfg_str = '0' + aac_cfg_str;
    }
    string aac_cfg;
    for (size_t i = 0; i < aac_cfg_str.size() / 2; ++i) {
        unsigned int cfg = 0;
        sscanf(aac_cfg_str.substr(i * 2, 2).data(), "%02X", &cfg);
        cfg &= 0x00FF;
        aac_cfg.push_back((char)cfg);
    }
    return std::make_shared<AACTrack>(aac_cfg);
}

RtpCodec::Ptr getRtpEncoderByCodecId(uint8_t pt) {
    return std::make_shared<AACRtpEncoder>();
}

RtpCodec::Ptr getRtpDecoderByCodecId() {
    return std::make_shared<AACRtpDecoder>();
}

RtmpCodec::Ptr getRtmpEncoderByTrack(const Track::Ptr &track) {
    return std::make_shared<AACRtmpEncoder>(track);
}

RtmpCodec::Ptr getRtmpDecoderByTrack(const Track::Ptr &track) {
    return std::make_shared<AACRtmpDecoder>(track);
}

// 判断外部输入的数据是否以 ADTS 头开头：是则 prefix=7，否则视为裸 AAC（prefix=0）
size_t aacPrefixSize(const char *data, size_t bytes) {
    uint8_t *ptr = (uint8_t *)data;
    size_t prefix = 0;
    if (!(bytes > ADTS_HEADER_LEN && ptr[0] == 0xFF && (ptr[1] & 0xF0) == 0xF0)) {
        return 0;
    }
    return ADTS_HEADER_LEN;
}

Frame::Ptr getFrameFromPtr(const char *data, size_t bytes, uint64_t dts, uint64_t pts) {
    return std::make_shared<FrameFromPtr>(CodecAAC, (char *)data, bytes, dts, pts, aacPrefixSize(data, bytes));
}

} // namespace

// 导出给 src/Extension/Factory.cpp 的 REGISTER_CODEC(aac_plugin) 注册
// RTSP 用 AACRtpEncoder/Decoder（RFC 3640），RTMP 用 AACRtmpEncoder/Decoder（FLV AAC 封装）
CodecPlugin aac_plugin = { getCodec,
                           getTrackByCodecId,
                           getTrackBySdp,
                           getRtpEncoderByCodecId,
                           getRtpDecoderByCodecId,
                           getRtmpEncoderByTrack,
                           getRtmpDecoderByTrack,
                           getFrameFromPtr };

} // namespace mediakit