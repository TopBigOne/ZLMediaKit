#include "G711Rtp.h"

namespace mediakit {

G711RtpEncoder::G711RtpEncoder(int sample_rate, int channels, int sample_bit) {
    _sample_rate = sample_rate;
    _channels = channels;
    _sample_bit = sample_bit;
}

void G711RtpEncoder::setOpt(int opt, const toolkit::Any &param) {
    if (opt == RTP_ENCODER_PKT_DUR_MS) {
        if (param.is<uint32_t>()) {
            auto dur = param.get<uint32_t>();
            if (dur < 20 || dur > 180) {
                WarnL << "set g711 rtp encoder  duration ms failed for " << dur;
                return;
            }
            // 向上 20ms 取整  [AUTO-TRANSLATED:b8a9e39e]
            // Round up to the nearest 20ms
            _pkt_dur_ms = (dur + 19) / 20 * 20;
        }
    }
}

/*
 * 重新切包 + 时间戳推算：
 *  - _buffer 中残留的是上一帧尾部数据，它们在时间上早于当前帧，
 *    因此本次第一包的起始时间 = 当前帧 pts - 残留字节对应的时长；
 *  - 之后每出一包 in_pts += _pkt_dur_ms；
 *  - 实际写入 RTP 的时间戳再向上对齐到 _pkt_dur_ms 的整数倍，使输出时间戳落在 20ms 网格上；
 *    数据是连续切出来的，相邻包理应正好差一格：对齐结果与“上一包 + 一格”只差一格以内（输入 pts 抖动导致的
 *    重复或跳格）时，直接用“上一包 + 一格”；偏差更大才认为输入时间戳真的跳变，按对齐结果重新同步。
 *  - mark 恒为 false，音频连续流不需要 mark。
 */
bool G711RtpEncoder::inputFrame(const Frame::Ptr &frame) {
    auto ptr = frame->data() + frame->prefixSize();
    auto size = frame->size() - frame->prefixSize();
    uint64_t in_pts;
    if (!_pkt_bytes) {
        in_pts = frame->pts();
        // G711压缩率固定是2倍
        // 例：20ms * 1ch * 2B * 8000 / 1000 / 2 = 160 字节
        _pkt_bytes = _pkt_dur_ms * _channels * (_sample_bit / 8) * _sample_rate / 1000 / 2;
    } else {
        in_pts = frame->pts() - _buffer.size() * _pkt_dur_ms / _pkt_bytes;
    }

    _buffer.append(ptr, size);

    while (_buffer.size() >= _pkt_bytes) {
        uint64_t tmp = (in_pts+_pkt_dur_ms-1)/_pkt_dur_ms*_pkt_dur_ms;
        if (_has_last_stamp) {
            auto expect = _last_stamp + _pkt_dur_ms;
            auto diff = (int64_t)(tmp - expect);
            if (diff >= -(int64_t)_pkt_dur_ms && diff <= (int64_t)_pkt_dur_ms) {
                tmp = expect;
            }
        }
        _last_stamp = tmp;
        _has_last_stamp = true;
        RtpCodec::inputRtp(getRtpInfo().makeRtp(TrackAudio, _buffer.data(), _pkt_bytes, false, tmp), false);
         in_pts += _pkt_dur_ms;
        _buffer.erase(0, _pkt_bytes);
    }
    return true;
}

} // namespace mediakit