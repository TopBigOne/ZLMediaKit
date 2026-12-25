#include "MP3Rtp.h"
#include "MP2A.h"
#define MPEG12_HEADER_LEN 4

namespace mediakit {

//MPEG Audio-specific header
/*
 0               1               2               3
 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|             MBZ               |            Frag_offset        |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
*/
    

MP3RtpEncoder::MP3RtpEncoder(int sample_rate, int channels, int sample_bit) {
    _sample_rate = sample_rate;
    _channels = channels;
    _sample_bit = sample_bit;
}

void MP3RtpEncoder::outputRtp(const char *data, size_t len, size_t offset, bool mark, uint64_t stamp) {
    auto rtp = getRtpInfo().makeRtp(TrackAudio, nullptr, len + 4, mark, stamp);
    auto payload = rtp->data() + RtpPacket::kRtpTcpHeaderSize + RtpPacket::kRtpHeaderSize;
    // MBZ = 0，Frag_offset = 本片在帧内的字节偏移（大端）
    payload[0] = 0;
    payload[1] = 0;
    payload[2] = offset >> 8;
    payload[3] = offset ;
    memcpy(payload + 4, data, len);
    RtpCodec::inputRtp(std::move(rtp), false);
}

bool MP3RtpEncoder::inputFrame(const Frame::Ptr &frame) {
    auto ptr = frame->data() + frame->prefixSize();
    auto size = frame->size() - frame->prefixSize();
    auto remain_size = size;
    auto max_size = getRtpInfo().getMaxSize() - MPEG12_HEADER_LEN;
    int  offset = 0;
    while (remain_size > 0) {
        if (remain_size <= max_size) {
            outputRtp(ptr, remain_size, offset, true, frame->dts());
            break;
        }
        outputRtp(ptr, max_size, offset, false, frame->dts());
        ptr += max_size;
        remain_size -= max_size;
        offset += max_size;
    }
    return true;
}

/////////////////////////////////////////////////////////////////////////////////////

MP3RtpDecoder::MP3RtpDecoder() {
    obtainFrame();
}

void MP3RtpDecoder::obtainFrame() {
    _frame = FrameImp::create();
    _frame->_codec_id = CodecMP3;
}

/*
 * 按 Frag_offset 重组分片（RFC 2250 3.5）：
 *  - Frag_offset == 0：一帧的首包（或未分片的完整包），出帧 dts/pts 取本包 RTP 时间戳；
 *    若此时还缓存着上一帧，说明上一帧的分片没收齐，丢弃；
 *  - Frag_offset != 0：后续分片，必须与缓存同一 RTP 时间戳且偏移等于已缓存字节数，否则视为丢包，整帧丢弃；
 *  - 何时算收齐：能解析出 MPEG 音频帧头时，按帧头算出的帧长判断（缓存 >= 帧长即完整，一包多帧也满足）；
 *    解析不出（free format 等）时退回看 mark 位（zl 的编码器在最后一片置 mark）。
 * 因此不会输出残缺帧。
 */
bool MP3RtpDecoder::inputRtp(const RtpPacket::Ptr &rtp, bool key_pos) {
    auto payload_size = rtp->getPayloadSize();
    if (payload_size <= MPEG12_HEADER_LEN) {
        return false;
    }
    auto ptr = rtp->getPayload();
    auto stamp = rtp->getStamp();
    uint16_t frag_offset = (ptr[2] << 8) | ptr[3];

    if (frag_offset == 0) {
        if (!_frame->_buffer.empty()) {
            if (getFrameLength()) {
                WarnL << "mp3 rtp fragment incomplete, drop it, size:" << _frame->_buffer.size();
                _frame->_buffer.clear();
            } else {
                // 无法得知帧长（free format 且发送端不置 mark），只能认为上一帧已完整
                flushData();
            }
        }
        _frame->_dts = rtp->getStampMS();
        _frame->_pts = _frame->_dts;
        _frag_stamp = stamp;
    } else if (_frame->_buffer.empty()) {
        // 首片丢失，等待下一帧首包
        return false;
    } else if (stamp != _frag_stamp || frag_offset != _frame->_buffer.size()) {
        WarnL << "mp3 rtp fragment lost, drop frame, expect offset:" << _frame->_buffer.size() << ", got:" << frag_offset;
        _frame->_buffer.clear();
        return false;
    }

    _frame->_buffer.append((char *)ptr + MPEG12_HEADER_LEN, payload_size - MPEG12_HEADER_LEN);

    auto frame_len = getFrameLength();
    if (frame_len ? _frame->size() >= frame_len : rtp->getHeader()->mark) {
        flushData();
    }
    return false;
}

// 按缓存开头的 MPEG 音频帧头计算帧长，解析不出时返回 0
size_t MP3RtpDecoder::getFrameLength() const {
    MpegAudioFrameInfo info;
    if (MpegAudioFrameInfo::parse((uint8_t *)_frame->data(), _frame->size(), info) && info.frame_size > 0) {
        return info.frame_size;
    }
    return 0;
}

void MP3RtpDecoder::flushData() {
    RtpCodec::inputFrame(_frame);
    obtainFrame();
}

} // namespace mediakit