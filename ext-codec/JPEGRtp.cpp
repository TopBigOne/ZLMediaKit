/*
 * RFC 2435 JPEG over RTP 的编解码实现（移植自 FFmpeg，因此保留了 av_log/AVERROR 等命名，
 * 这里用宏把它们映射到 zl 的日志与返回码）。头格式说明见 JPEGRtp.h 文件头。
 *
 * 文件结构：
 *   1. JPEG marker 枚举 + 一个带越界保护的字节写入器（PutByteContext，仿 FFmpeg bytestream2）
 *   2. 标准量化表 / 标准 Huffman 表（JPEG 标准附录 K）
 *   3. jpeg_create_header ：接收端按 RFC 2435 附录 A 重建 JFIF 头
 *   4. jpeg_parse_packet  ：解析一个 RTP 负载并重组帧
 *   5. rtpSendJpeg        ：发送端预解析 JPEG 头并分片打包
 */
#include "JPEGRtp.h"
#include "JPEG.h"

using namespace std;
using namespace mediakit;

namespace {
// Prevent unbounded memory growth from malformed/hostile RTP/JPEG streams.
constexpr size_t kMaxRtpJpegFrameSize = 16 * 1024 * 1024;
}

#define AV_WB24(p, d)                                                                                                  \
    do {                                                                                                               \
        ((uint8_t *)(p))[2] = (d);                                                                                     \
        ((uint8_t *)(p))[1] = (d) >> 8;                                                                                \
        ((uint8_t *)(p))[0] = (d) >> 16;                                                                               \
    } while (0)

#define AV_WB16(p, d)                                                                                                  \
    do {                                                                                                               \
        ((uint8_t *)(p))[1] = (d);                                                                                     \
        ((uint8_t *)(p))[0] = (d) >> 8;                                                                           \
    } while (0)

#define AV_WB8(p, d)  do { ((uint8_t*)(p))[0] = (d); } while(0)

/* JPEG marker codes */
enum JpegMarker {
    /* start of frame */
    SOF0 = 0xc0,       /* baseline */
    SOF1 = 0xc1,       /* extended sequential, huffman */
    SOF2 = 0xc2,       /* progressive, huffman */
    SOF3 = 0xc3,       /* lossless, huffman */

    SOF5 = 0xc5,       /* differential sequential, huffman */
    SOF6 = 0xc6,       /* differential progressive, huffman */
    SOF7 = 0xc7,       /* differential lossless, huffman */
    JPG = 0xc8,       /* reserved for JPEG extension */
    SOF9 = 0xc9,       /* extended sequential, arithmetic */
    SOF10 = 0xca,       /* progressive, arithmetic */
    SOF11 = 0xcb,       /* lossless, arithmetic */

    SOF13 = 0xcd,       /* differential sequential, arithmetic */
    SOF14 = 0xce,       /* differential progressive, arithmetic */
    SOF15 = 0xcf,       /* differential lossless, arithmetic */

    DHT = 0xc4,       /* define huffman tables */

    DAC = 0xcc,       /* define arithmetic-coding conditioning */

    /* restart with modulo 8 count "m" */
    RST0 = 0xd0,
    RST1 = 0xd1,
    RST2 = 0xd2,
    RST3 = 0xd3,
    RST4 = 0xd4,
    RST5 = 0xd5,
    RST6 = 0xd6,
    RST7 = 0xd7,

    SOI = 0xd8,       /* start of image */
    EOI = 0xd9,       /* end of image */
    SOS = 0xda,       /* start of scan */
    DQT = 0xdb,       /* define quantization tables */
    DNL = 0xdc,       /* define number of lines */
    DRI = 0xdd,       /* define restart interval */
    DHP = 0xde,       /* define hierarchical progression */
    EXP = 0xdf,       /* expand reference components */

    APP0 = 0xe0,
    APP1 = 0xe1,
    APP2 = 0xe2,
    APP3 = 0xe3,
    APP4 = 0xe4,
    APP5 = 0xe5,
    APP6 = 0xe6,
    APP7 = 0xe7,
    APP8 = 0xe8,
    APP9 = 0xe9,
    APP10 = 0xea,
    APP11 = 0xeb,
    APP12 = 0xec,
    APP13 = 0xed,
    APP14 = 0xee,
    APP15 = 0xef,

    JPG0 = 0xf0,
    JPG1 = 0xf1,
    JPG2 = 0xf2,
    JPG3 = 0xf3,
    JPG4 = 0xf4,
    JPG5 = 0xf5,
    JPG6 = 0xf6,
    SOF48 = 0xf7,       ///< JPEG-LS
    LSE = 0xf8,       ///< JPEG-LS extension parameters
    JPG9 = 0xf9,
    JPG10 = 0xfa,
    JPG11 = 0xfb,
    JPG12 = 0xfc,
    JPG13 = 0xfd,

    COM = 0xfe,       /* comment */

    TEM = 0x01,       /* temporary private use for arithmetic coding */

    /* 0x02 -> 0xbf reserved */
};

// 带边界检查的顺序写入器：空间不足时置 eof 并停止写入，避免重建头时写爆栈上的 hdr[1024]
typedef struct PutByteContext {
    uint8_t *buffer, *buffer_end, *buffer_start;
    int eof;
} PutByteContext;

static void bytestream2_init_writer(PutByteContext *p, uint8_t *buf, int buf_size) {
    assert(buf_size >= 0);
    p->buffer = buf;
    p->buffer_start = buf;
    p->buffer_end = buf + buf_size;
    p->eof = 0;
}

static inline void bytestream2_put_byte(PutByteContext *p, uint8_t value) {
    if (!p->eof && (p->buffer_end - p->buffer >= 1)) {
        p->buffer[0] = value;
        p->buffer += 1;
    } else {
        p->eof = 1;
    }
}

static inline void bytestream2_put_be16(PutByteContext *p, uint16_t value) {
    if (!p->eof && (p->buffer_end - p->buffer >= 2)) {
        p->buffer[0] = value >> 8;
        p->buffer[1] = value & 0x00FF;
        p->buffer += 2;
    } else {
        p->eof = 1;
    }
}

static inline void bytestream2_put_be24(PutByteContext *p, uint32_t value) {
    if (!p->eof && (p->buffer_end - p->buffer >= 3)) {
        p->buffer[0] = value >> 16;
        p->buffer[1] = value >> 8;
        p->buffer[2] = value & 0x00FF;
        p->buffer += 3;
    } else {
        p->eof = 1;
    }
}

static unsigned int bytestream2_put_buffer(PutByteContext *p, const uint8_t *src, unsigned int size) {
    int size2 = 0;
    if (p->eof) {
        return 0;
    }
    size2 = MIN(p->buffer_end - p->buffer, size);
    if (size2 != (int)size) {
        p->eof = 1;
    }
    memcpy(p->buffer, src, size2);
    p->buffer += size2;
    return size2;
}

static inline int bytestream2_tell_p(PutByteContext *p) {
    return (int) (p->buffer - p->buffer_start);
}

static inline void avio_write(string &str, const void *ptr, size_t size) {
    str.append((char *) ptr, size);
}

//////////////////////////////////////////////////////////////////////////////////////////////////

/*
 * RFC 2435 附录 A 给出的标准量化表（前 64 个亮度，后 64 个色度，zig-zag 顺序），
 * 对应 JPEG 标准 K.1 表在质量 50 时的取值；Q=1~99 时按 create_default_qtables 的公式缩放。
 */
static const uint8_t default_quantizers[128] = {
        /* luma table */
        16, 11, 12, 14, 12, 10, 16, 14,
        13, 14, 18, 17, 16, 19, 24, 40,
        26, 24, 22, 22, 24, 49, 35, 37,
        29, 40, 58, 51, 61, 60, 57, 51,
        56, 55, 64, 72, 92, 78, 64, 68,
        87, 69, 55, 56, 80, 109, 81, 87,
        95, 98, 103, 104, 103, 62, 77, 113,
        121, 112, 100, 120, 92, 101, 103, 99,

        /* chroma table */
        17, 18, 18, 24, 21, 24, 47, 26,
        26, 47, 99, 66, 56, 66, 99, 99,
        99, 99, 99, 99, 99, 99, 99, 99,
        99, 99, 99, 99, 99, 99, 99, 99,
        99, 99, 99, 99, 99, 99, 99, 99,
        99, 99, 99, 99, 99, 99, 99, 99,
        99, 99, 99, 99, 99, 99, 99, 99,
        99, 99, 99, 99, 99, 99, 99, 99
};


/* Set up the standard Huffman tables (cf. JPEG standard section K.3) */
/* IMPORTANT: these are only valid for 8-bit data precision! */
/*
 * RFC 2435 规定只能使用这套标准 Huffman 表（RTP 里不传 DHT）：
 *   bits_xxx[1..16] 为码长 1~16 的码字个数（下标 0 不用），val_xxx 为按码长排序的符号值。
 *   接收端用它们重建 DHT；发送端用它们校验输入 JPEG 是否使用了标准表。
 */
const uint8_t avpriv_mjpeg_bits_dc_luminance[17] =
        { /* 0-base */ 0, 0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0};
const uint8_t avpriv_mjpeg_val_dc[12] =
        {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};

const uint8_t avpriv_mjpeg_bits_dc_chrominance[17] =
        { /* 0-base */ 0, 0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0};

const uint8_t avpriv_mjpeg_bits_ac_luminance[17] =
        { /* 0-base */ 0, 0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 0x7d};
const uint8_t avpriv_mjpeg_val_ac_luminance[] =
        {0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12,
         0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07,
         0x22, 0x71, 0x14, 0x32, 0x81, 0x91, 0xa1, 0x08,
         0x23, 0x42, 0xb1, 0xc1, 0x15, 0x52, 0xd1, 0xf0,
         0x24, 0x33, 0x62, 0x72, 0x82, 0x09, 0x0a, 0x16,
         0x17, 0x18, 0x19, 0x1a, 0x25, 0x26, 0x27, 0x28,
         0x29, 0x2a, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39,
         0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49,
         0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59,
         0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69,
         0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79,
         0x7a, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89,
         0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98,
         0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7,
         0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6,
         0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5,
         0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4,
         0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe1, 0xe2,
         0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea,
         0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8,
         0xf9, 0xfa
        };

const uint8_t avpriv_mjpeg_bits_ac_chrominance[17] =
        { /* 0-base */ 0, 0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 0x77};

const uint8_t avpriv_mjpeg_val_ac_chrominance[] =
        {0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21,
         0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61, 0x71,
         0x13, 0x22, 0x32, 0x81, 0x08, 0x14, 0x42, 0x91,
         0xa1, 0xb1, 0xc1, 0x09, 0x23, 0x33, 0x52, 0xf0,
         0x15, 0x62, 0x72, 0xd1, 0x0a, 0x16, 0x24, 0x34,
         0xe1, 0x25, 0xf1, 0x17, 0x18, 0x19, 0x1a, 0x26,
         0x27, 0x28, 0x29, 0x2a, 0x35, 0x36, 0x37, 0x38,
         0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48,
         0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58,
         0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68,
         0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78,
         0x79, 0x7a, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87,
         0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96,
         0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5,
         0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4,
         0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3,
         0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2,
         0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda,
         0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9,
         0xea, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8,
         0xf9, 0xfa
        };

/**
 * 写一张 DHT 表：Tc/Th(1 字节，高 4 位 0=DC/1=AC，低 4 位表号) + 16 字节码长计数 + n 个符号值。
 * 返回写入的字节数（17 + n），用于回填 DHT 段长度。
 */
static int jpeg_create_huffman_table(PutByteContext *p, int table_class,
                                     int table_id, const uint8_t *bits_table,
                                     const uint8_t *value_table) {
    int i = 0, n = 0;

    bytestream2_put_byte(p, table_class << 4 | table_id);

    for (i = 1; i <= 16; i++) {
        n += bits_table[i];
        bytestream2_put_byte(p, bits_table[i]);
    }

    for (i = 0; i < n; i++) {
        bytestream2_put_byte(p, value_table[i]);
    }
    return n + 17;
}

static void jpeg_put_marker(PutByteContext *pbc, int code) {
    bytestream2_put_byte(pbc, 0xff);
    bytestream2_put_byte(pbc, code);
}

/**
 * 按 RFC 2435 附录 A 重建 JFIF 头，拼在扫描数据前面就是一张可解码的 baseline JPEG：
 *   SOI -> APP0(JFIF) -> [DRI] -> DQT -> DHT(4 张标准表) -> SOF0 -> SOS
 * @param type      0: 4:2:2（Y 采样 2x1），1: 4:2:0（Y 采样 2x2）
 * @param w,h       以 8 像素为单位的宽高（来自 RTP 主头）
 * @param qtable    量化表数据，每表 64 字节；nb_qtable 通常为 2（亮度 + 色度）
 * @param dri       restart interval，非 0 时写 DRI 段
 * @return 头部总字节数（若 buf 不够大，写入器会截断，返回值为实际写入长度）
 */
static int jpeg_create_header(uint8_t *buf, int size, uint32_t type, uint32_t w,
                              uint32_t h, const uint8_t *qtable, int nb_qtable,
                              int dri) {
    PutByteContext pbc;
    uint8_t *dht_size_ptr;
    int dht_size = 0, i = 0;

    bytestream2_init_writer(&pbc, buf, size);

    /* Convert from blocks to pixels. */
    w <<= 3;
    h <<= 3;

    /* SOI */
    jpeg_put_marker(&pbc, SOI);

    /* JFIF header */
    // APP0 段：长度 16 | "JFIF\0" | 版本 | 密度单位 0(无单位) | X/Y 密度 1:1 | 无缩略图
    // SOI(2) + APP0(18) 正好 20 字节（JPEGFrame::kJFIFSize 即按此取的最小帧长）
    jpeg_put_marker(&pbc, APP0);
    bytestream2_put_be16(&pbc, 16);
    bytestream2_put_buffer(&pbc, (const uint8_t *) "JFIF", 5);
    bytestream2_put_be16(&pbc, 0x0201);
    bytestream2_put_byte(&pbc, 0);
    bytestream2_put_be16(&pbc, 1);
    bytestream2_put_be16(&pbc, 1);
    bytestream2_put_byte(&pbc, 0);
    bytestream2_put_byte(&pbc, 0);

    // 只有 RTP type 带 0x40（Restart Marker 头）时才有 DRI，告诉解码器每隔多少 MCU 出现一个 RSTn
    if (dri) {
        jpeg_put_marker(&pbc, DRI);
        bytestream2_put_be16(&pbc, 4);
        bytestream2_put_be16(&pbc, dri);
    }

    /* DQT */
    // 一个 DQT 段装下所有表：每张表 1 字节 Pq/Tq（精度 0=8bit，表号 i）+ 64 字节
    jpeg_put_marker(&pbc, DQT);
    bytestream2_put_be16(&pbc, 2 + nb_qtable * (1 + 64));

    for (i = 0; i < nb_qtable; i++) {
        bytestream2_put_byte(&pbc, i);

        /* Each table is an array of 64 values given in zig-zag
         * order, identical to the format used in a JFIF DQT
         * marker segment. */
        bytestream2_put_buffer(&pbc, qtable + 64 * i, 64);
    }

    /* DHT */
    // 先占位 2 字节长度，写完 4 张表（DC 亮/色、AC 亮/色）后再回填
    jpeg_put_marker(&pbc, DHT);
    dht_size_ptr = pbc.buffer;
    bytestream2_put_be16(&pbc, 0);

    dht_size = 2;
    dht_size += jpeg_create_huffman_table(&pbc, 0, 0, avpriv_mjpeg_bits_dc_luminance,
                                          avpriv_mjpeg_val_dc);
    dht_size += jpeg_create_huffman_table(&pbc, 0, 1, avpriv_mjpeg_bits_dc_chrominance,
                                          avpriv_mjpeg_val_dc);
    dht_size += jpeg_create_huffman_table(&pbc, 1, 0, avpriv_mjpeg_bits_ac_luminance,
                                          avpriv_mjpeg_val_ac_luminance);
    dht_size += jpeg_create_huffman_table(&pbc, 1, 1, avpriv_mjpeg_bits_ac_chrominance,
                                          avpriv_mjpeg_val_ac_chrominance);
    AV_WB16(dht_size_ptr, dht_size);

    /* SOF0 */
    // baseline、8bit、3 分量 YCbCr。Y 的水平采样固定 2，垂直采样 type=1 时为 2（4:2:0）、type=0 时为 1（4:2:2）；
    // Cb/Cr 都是 1x1。Y 用 0 号量化表，Cb/Cr 有两张表时用 1 号表，否则共用 0 号
    jpeg_put_marker(&pbc, SOF0);
    bytestream2_put_be16(&pbc, 17); /* size */
    bytestream2_put_byte(&pbc, 8); /* bits per component */
    bytestream2_put_be16(&pbc, h);
    bytestream2_put_be16(&pbc, w);
    bytestream2_put_byte(&pbc, 3); /* number of components */
    bytestream2_put_byte(&pbc, 1); /* component number */
    bytestream2_put_byte(&pbc, (2 << 4) | (type ? 2 : 1)); /* hsample/vsample */
    bytestream2_put_byte(&pbc, 0); /* matrix number */
    bytestream2_put_byte(&pbc, 2); /* component number */
    bytestream2_put_byte(&pbc, 1 << 4 | 1); /* hsample/vsample */
    bytestream2_put_byte(&pbc, nb_qtable == 2 ? 1 : 0); /* matrix number */
    bytestream2_put_byte(&pbc, 3); /* component number */
    bytestream2_put_byte(&pbc, 1 << 4 | 1); /* hsample/vsample */
    bytestream2_put_byte(&pbc, nb_qtable == 2 ? 1 : 0); /* matrix number */

    /* SOS */
    // 3 个分量：Y 用 DC0/AC0（0x00），Cb/Cr 用 DC1/AC1（0x11=17）；Ss=0 Se=63 Ah/Al=0（baseline 一次扫完）
    // SOS 之后紧跟的就是 RTP 负载里的扫描数据
    jpeg_put_marker(&pbc, SOS);
    bytestream2_put_be16(&pbc, 12);
    bytestream2_put_byte(&pbc, 3);
    bytestream2_put_byte(&pbc, 1);
    bytestream2_put_byte(&pbc, 0);
    bytestream2_put_byte(&pbc, 2);
    bytestream2_put_byte(&pbc, 17);
    bytestream2_put_byte(&pbc, 3);
    bytestream2_put_byte(&pbc, 17);
    bytestream2_put_byte(&pbc, 0);
    bytestream2_put_byte(&pbc, 63);
    bytestream2_put_byte(&pbc, 0);

    /* Return the length in bytes of the JPEG header. */
    return bytestream2_tell_p(&pbc);
}

static inline int av_clip(int a, int amin, int amax) {
    if (a < amin) { return amin; }
    else if (a > amax) { return amax; }
    else { return a; }
}

/**
 * RFC 2435 附录 A 的 MakeTables：Q(1~99) 是 IJG 风格的质量因子，
 *   Q < 50 : S = 5000 / Q      （质量越低缩放越大，量化越粗）
 *   Q >= 50: S = 200 - 2 * Q   （Q=50 时 S=100 即原表，Q 接近 100 时趋近 1）
 * 每项 = (标准表值 * S + 50) / 100，并钳到 [1, 255]。输出 128 字节 = 亮度表 + 色度表。
 */
static void create_default_qtables(uint8_t *qtables, uint8_t q) {
    int factor = q;
    int i = 0;
    uint16_t S;

    factor = av_clip(q, 1, 99);

    if (q < 50) {
        S = 5000 / factor;
    } else {
        S = 200 - factor * 2;
    }

    for (i = 0; i < 128; i++) {
        int val = (default_quantizers[i] * S + 50) / 100;

        /* Limit the quantizers to 1 <= q <= 255. */
        val = av_clip(val, 1, 255);
        qtables[i] = val;
    }
}

// FFmpeg 风格返回码 / 标志位 / 日志宏的本地映射（jpeg_parse_packet 返回 0 表示一帧完整）
#define AVERROR_INVALIDDATA -1
#define AVERROR_PATCHWELCOME -2
#define AVERROR_EAGAIN -3
#define RTP_FLAG_KEY    0x1 ///< RTP packet contains a keyframe
#define RTP_FLAG_MARKER 0x2 ///< RTP marker bit was set for this packet
#define av_log(ctx, level, ...)  PrintD(__VA_ARGS__)

#ifndef AV_RB24
#   define AV_RB24(x)                           \
    ((((const uint8_t*)(x))[0] << 16) |         \
     (((const uint8_t*)(x))[1] <<  8) |         \
     ((const uint8_t*)(x))[2])
#endif

#define AV_RB8(x)     (((const uint8_t*)(x))[0])

#ifndef AV_RB16
#   define AV_RB16(x)    ((((const uint8_t*)(x))[0] << 8) | (((const uint8_t*)(x))[1] ))
#endif

/**
 * 解析一个 RTP/JPEG 负载并累积到 jpeg->frame。
 * 流程：
 *   1. 解析 8 字节主头（offset/type/Q/宽高），type & 0x40 时再解析 4 字节 Restart Marker 头；
 *   2. offset == 0（帧首包）：确定量化表 —— Q>=128 取带内表或缓存表，Q 在 1~99 用标准表缩放；
 *      然后清空旧帧（上一帧若未收到 marker 包就直接丢弃），重建 JFIF 头写入 frame；
 *   3. 校验：必须先收到首包、时间戳一致、offset 等于已收扫描数据长度（不等即中间丢包）；
 *   4. 追加扫描数据；marker 包补 FF D9(EOI) 并返回 0 表示一帧完整，否则返回 EAGAIN 继续等。
 * 出错时多数分支直接返回、等待下一个 offset==0 的包重新同步。
 * @param timestamp 本包 RTP 时间戳（90kHz）
 * @param type      输出 RFC 2435 type（已去掉 0x40 位），作为 JPEGFrame 的 pix_type
 */
static int jpeg_parse_packet(void *ctx, PayloadContext *jpeg, uint32_t *timestamp, const uint8_t *buf, int len,
                             uint16_t seq, int flags, uint8_t *type) {
    uint8_t q = 0, width = 0, height = 0;
    const uint8_t *qtables = NULL;
    uint16_t qtable_len = 0;
    uint32_t off = 0;
    int ret = 0, dri = 0;

    if (len < 8) {
        av_log(ctx, AV_LOG_ERROR, "Too short RTP/JPEG packet.\n");
        return AVERROR_INVALIDDATA;
    }

    /* Parse the main JPEG header. */
    // buf[0] 是 Type-specific，type 0/1 下无意义，直接忽略
    off = AV_RB24(buf + 1);  /* fragment byte offset */
    *type = AV_RB8(buf + 4);   /* id of jpeg decoder params */
    q = AV_RB8(buf + 5);   /* quantization factor (or table id) */
    width = AV_RB8(buf + 6);   /* frame width in 8 pixel blocks */
    height = AV_RB8(buf + 7);   /* frame height in 8 pixel blocks */
    buf += 8;
    len -= 8;

    // type 64~127：主头后有 4 字节 Restart Marker 头，只取前 16 bit 的 restart interval，
    // F/L/Restart Count 用于按 restart 区间独立解码，这里按整帧重组所以忽略
    if (*type & 0x40) {
        if (len < 4) {
            av_log(ctx, AV_LOG_ERROR, "Too short RTP/JPEG packet.\n");
            return AVERROR_INVALIDDATA;
        }
        dri = AV_RB16(buf);
        buf += 4;
        len -= 4;
        *type &= ~0x40;
    }
    // 只支持 RFC 2435 定义的 type 0/1；2~63 保留，128~255 为动态定义，均不支持
    if (*type > 1) {
        av_log(ctx, AV_LOG_ERROR, "RTP/JPEG type %d", (int) *type);
        return AVERROR_PATCHWELCOME;
    }

    /* Parse the quantization table header. */
    // 量化表头只会出现在帧首包（offset == 0），后续分片只有主头（+ restart 头）
    if (off == 0) {
        /* Start of JPEG data packet. */
        uint8_t new_qtables[128];
        uint8_t hdr[1024];

        // Q 128~255：量化表随流传输。Length>0 时表在包内；Length==0 表示沿用之前同一 Q 值收到的表。
        // Q==255 的表每帧都可能不同，RFC 规定不得缓存，所以只缓存 128~254
        if (q > 127) {
            uint8_t precision;
            if (len < 4) {
                av_log(ctx, AV_LOG_ERROR, "Too short RTP/JPEG packet.\n");
                return AVERROR_INVALIDDATA;
            }

            /* The first byte is reserved for future use. */
            precision = AV_RB8(buf + 1);    /* size of coefficients */
            qtable_len = AV_RB16(buf + 2);   /* length in bytes */
            buf += 4;
            len -= 4;

            if (precision) {
                av_log(ctx, AV_LOG_WARNING, "Only 8-bit precision is supported.\n");
            }

            if (qtable_len > 0) {
                if (len < qtable_len) {
                    av_log(ctx, AV_LOG_ERROR, "Too short RTP/JPEG packet.\n");
                    return AVERROR_INVALIDDATA;
                }
                qtables = buf;
                buf += qtable_len;
                len -= qtable_len;
                if (q < 255) {
                    if (jpeg->qtables_len[q - 128] &&
                        (jpeg->qtables_len[q - 128] != qtable_len ||
                         memcmp(qtables, &jpeg->qtables[q - 128][0], qtable_len))) {
                        av_log(ctx, AV_LOG_WARNING,
                               "Quantization tables for q=%d changed\n", q);
                    } else if (!jpeg->qtables_len[q - 128] && qtable_len <= 128) {
                        memcpy(&jpeg->qtables[q - 128][0], qtables,
                               qtable_len);
                        jpeg->qtables_len[q - 128] = qtable_len;
                    }
                }
            } else {
                if (q == 255) {
                    av_log(ctx, AV_LOG_ERROR,
                           "Invalid RTP/JPEG packet. Quantization tables not found.\n");
                    return AVERROR_INVALIDDATA;
                }
                if (!jpeg->qtables_len[q - 128]) {
                    av_log(ctx, AV_LOG_ERROR,
                           "No quantization tables known for q=%d yet.\n", q);
                    return AVERROR_INVALIDDATA;
                }
                qtables = &jpeg->qtables[q - 128][0];
                qtable_len = jpeg->qtables_len[q - 128];
            }
        } else { /* q <= 127 */
            // Q 1~99：用标准表按质量因子缩放；0 和 100~127 为保留值
            if (q == 0 || q > 99) {
                av_log(ctx, AV_LOG_ERROR, "Reserved q value %d\n", q);
                return AVERROR_INVALIDDATA;
            }
            create_default_qtables(new_qtables, q);
            qtables = new_qtables;
            qtable_len = sizeof(new_qtables);
        }

        /* Skip the current frame in case of the end packet
         * has been lost somewhere. */
        jpeg->frame.clear();
        jpeg->frame.reserve(1024 + len);
        jpeg->timestamp = *timestamp;

        /* Generate a frame and scan headers that can be prepended to the
         * RTP/JPEG data payload to produce a JPEG compressed image in
         * interchange format. */
        // 表数 = 长度 / 64（8bit 精度下每表 64 字节）
        jpeg->hdr_size = jpeg_create_header(hdr, sizeof(hdr), *type, width,
                                            height, qtables,
                                            qtable_len / 64, dri);

        if ((size_t)jpeg->hdr_size > kMaxRtpJpegFrameSize) {
            jpeg->frame.clear();
            av_log(ctx, AV_LOG_ERROR,
                   "RTP/JPEG header is too large; dropping frame.\n");
            return AVERROR_INVALIDDATA;
        }

        /* Copy JPEG header to frame buffer. */
        avio_write(jpeg->frame, hdr, jpeg->hdr_size);
    }

    if (jpeg->frame.empty()) {
        av_log(ctx, AV_LOG_ERROR,
               "Received packet without a start chunk; dropping frame.\n");
        return AVERROR_EAGAIN;
    }

    if (jpeg->timestamp != *timestamp) {
        /* Skip the current frame if timestamp is incorrect.
         * A start packet has been lost somewhere. */
        jpeg->frame.clear();
        av_log(ctx, AV_LOG_ERROR, "RTP timestamps don't match.\n");
        return AVERROR_INVALIDDATA;
    }

    // fragment offset 必须正好等于已累积的扫描数据长度，否则说明中间有包丢失或乱序。
    // 这里只返回 EAGAIN 不清空 frame，后续分片也都会对不上，直到下一个首包到来时被清掉
    if (off != jpeg->frame.size() - jpeg->hdr_size) {
        av_log(ctx, AV_LOG_ERROR,
               "Missing packets; dropping frame.\n");
        return AVERROR_EAGAIN;
    }

    if (jpeg->frame.size() + len + 2 > kMaxRtpJpegFrameSize) {
        jpeg->frame.clear();
        av_log(ctx, AV_LOG_ERROR,
               "RTP/JPEG frame is too large; dropping frame.\n");
        return AVERROR_INVALIDDATA;
    }

    /* Copy data to frame buffer. */
    avio_write(jpeg->frame, buf, len);

    // RTP marker 标记一帧的最后一个分片；RFC 2435 负载不含 EOI，需要补上 FF D9 才是合法 JPEG
    if (flags & RTP_FLAG_MARKER) {
        /* End of JPEG data packet. */
        uint8_t buf[2] = {0xff, EOI};

        /* Put EOI marker. */
        avio_write(jpeg->frame, buf, sizeof(buf));
        return 0;
    }

    return AVERROR_EAGAIN;
}

//----------------------------------------------------------------------------------
#define DEF(type, name, bytes, write)                                                                                  \
    static inline void bytestream_put_##name(uint8_t **b, const type value) {                                          \
        write(*b, value);                                                                                              \
        (*b) += bytes;                                                                                                 \
    }

DEF(unsigned int, be24, 3, AV_WB24)
DEF(unsigned int, be16, 2, AV_WB16)
DEF(unsigned int, byte, 1, AV_WB8)

static inline void bytestream_put_buffer(uint8_t **b, const uint8_t *src, unsigned int size) {
    memcpy(*b, src, size);
    (*b) += size;
}

/**
 * 发送一帧 JPEG（移植自 FFmpeg ff_rtp_send_jpeg）。
 * 1. 从 SOI 起按标记段逐段解析 JPEG 头部（每段先校验段长不越界，段内读取不超出本段）：
 *      DQT  -> 记下各量化表指针（最多 4 张），首包放进量化表头；
 *      SOF0 -> 校验色度为 1x1 采样；按 Y 采样因子确定 type（0x21 -> 0 即 4:2:2，0x22 -> 1 即 4:2:0，
 *              其它采样 RFC 2435 无法表达，沿用传入值）；取以 8 像素为单位的宽高；
 *      DHT  -> 逐表比对是否为标准 Huffman 表，RFC 2435 不传 DHT，非标准表接收端无法解码；
 *      DRI  -> 置 type |= 0x40 并取 restart interval；
 *      APPn/COM 等其它段 -> 整段跳过（EXIF/缩略图内部的标记不会被误认）；
 *      SOS  -> 头部结束，i 跳到扫描数据起点后 break。
 * 2. 去掉头部与结尾 EOI，只剩扫描数据（RFC 2435 负载从扫描数据开始）；
 * 3. 按 MTU 分片：每片 = 主头(8) [+ restart 头(4)] [+ 首片量化表头(4 + 64*n)] + 数据，
 *    有 DQT 时 Q=255（表随首包传、接收端不缓存）；无 DQT 时 Q=50（RFC 2435 中 Q=50 即标准量化表），
 *    offset 递增，最后一片置 marker，时间戳全帧一致。
 */
void JPEGRtpEncoder::rtpSendJpeg(const uint8_t *buf, int size, uint64_t pts, uint8_t type)
{
    const uint8_t *qtables[4] = { NULL };
    int nb_qtables = 0;
    uint8_t w { 0 }, h { 0 };
    uint8_t *p;
    int off = 0; /* fragment offset of the current JPEG frame */
    int len;
    int i;
    int default_huffman_tables = 0;
    uint8_t *out = nullptr;
    uint16_t restart_interval = 0;
    bool found_sos = false;

    /* preparse the header for getting some info */
    // 按标记段遍历：FF xx | Len(2，含自身) | 段内容；SOI/RSTn/TEM 没有长度字段，段间 FF 为填充字节
    for (i = 0; i + 4 <= size;) {
        int marker, seg_len, seg_end;
        if (buf[i] != 0xff) {
            av_log(s1, AV_LOG_ERROR, "Invalid JPEG marker. Aborted!\n");
            return;
        }
        marker = buf[i + 1];
        if (marker == 0xff) {
            i++;
            continue;
        }
        if (marker == SOI || marker == TEM || (marker >= RST0 && marker <= RST7)) {
            i += 2;
            continue;
        }
        if (marker == EOI) {
            break;
        }
        seg_len = AV_RB16(&buf[i + 2]);
        seg_end = i + 2 + seg_len;
        if (seg_len < 2 || seg_end > size) {
            av_log(s1, AV_LOG_ERROR, "Too short JPEG header. Aborted!\n");
            return;
        }

        if (marker == DQT) {
            int tables, j;
            /* a quantization table is 64 bytes long */
            // DQT 段长度 Lq 含 2 字节自身，每表 1 字节 Pq/Tq + 64 字节，整除 65 即表数；
            // 表数据从 buf[i+5] 开始（FF DB | Lq(2) | Pq/Tq(1)），表间距 65
            tables = seg_len / 65;
            if (i + 4 + tables * 65 > seg_end) {
                av_log(s1, AV_LOG_ERROR, "Too short JPEG header. Aborted!\n");
                return;
            }
            if (tables && (buf[i + 4] & 0xF0))
                av_log(s1, AV_LOG_WARNING,
                       "Only 8-bit precision is supported.\n");
            if (nb_qtables + tables > 4) {
                av_log(s1, AV_LOG_ERROR, "Invalid number of quantisation tables\n");
                return;
            }

            for (j = 0; j < tables; j++)
                qtables[nb_qtables + j] = buf + i + 5 + j * 65;
            nb_qtables += tables;
        } else if (marker == SOF0) {
            int width, height;
            // SOF0 段：Lf(2) | P(1) | Y(2) | X(2) | Nf(1) | 每分量 3 字节（Ci, Hi/Vi, Tqi），3 分量时 Lf = 17
            if (seg_len < 17) {
                av_log(s1, AV_LOG_ERROR,
                       "Only 3-component JPEG is supported. Aborted!\n");
                return;
            }
            // buf[i+14]/buf[i+17] 是第 2、3 分量（Cb/Cr）的采样因子，必须为 0x11（1x1），
            // 因为 RFC 2435 只能表达 Y 为 2x1/2x2、色度 1x1 的情形
            if (buf[i + 14] != 17 || buf[i + 17] != 17) {
                av_log(s1, AV_LOG_ERROR,
                       "Only 1x1 chroma blocks are supported. Aborted!\n");
                return;
            }
            // buf[i+11] 是 Y 的采样因子，与解码端 jpeg_create_header 的含义一致：
            // 0x21（2x1）-> type 0（4:2:2），0x22（2x2）-> type 1（4:2:0）；保留可能已置的 0x40（DRI）位
            if (buf[i + 11] == 0x21) {
                type &= 0x40;
            } else if (buf[i + 11] == 0x22) {
                type = (type & 0x40) | 1;
            } else {
                av_log(s1, AV_LOG_WARNING, "Unsupported luma sampling for RFC 2435.\n");
            }
            height = buf[i + 5] * 256 + buf[i + 6];
            width = buf[i + 7] * 256 + buf[i + 8];
            // RTP 主头宽高以 8 像素为单位且只有 1 字节，超过 2040 像素会被截断（RFC 2435 本身的限制）
            if ((width > 2040 || height > 2040) && !_size_warned) {
                _size_warned = true;
                WarnL << "JPEG resolution " << width << "x" << height
                      << " exceeds RFC 2435 limit 2040x2040, width/height in RTP header will be truncated";
            }
            h = height / 8;
            w = width / 8;
        } else if (marker == DHT) {
            // default_huffman_tables 位图：bit0~3 依次为 DC 亮度/DC 色度/AC 亮度/AC 色度 与标准表一致，
            // bit4 表示"见过 DHT 段"。最终必须是 0（无 DHT，隐含标准表）或 31（4 张全是标准表）。
            // 一张 DC 表 = 1(Tc/Th) + 16 + 12 = 29 字节，AC 表 = 1 + 16 + 162 = 179 字节
            // j 从段长字段的第 2 字节开始，buf[j+1] 为每张表的 Tc/Th；dht_size 为段内剩余字节，保证读取不出段
            int dht_size = seg_len - 2;
            int j = i + 3;
            default_huffman_tables |= 1 << 4;
            while (dht_size > 0)
                switch (buf[j + 1]) {
                case 0x00:
                    if (   dht_size >= 29
                        && !memcmp(buf + j +  2, avpriv_mjpeg_bits_dc_luminance + 1, 16)
                        && !memcmp(buf + j + 18, avpriv_mjpeg_val_dc, 12)) {
                        default_huffman_tables |= 1;
                        j += 29;
                        dht_size -= 29;
                    } else {
                        j += dht_size;
                        dht_size = 0;
                    }
                    break;
                case 0x01:
                    if (   dht_size >= 29
                        && !memcmp(buf + j +  2, avpriv_mjpeg_bits_dc_chrominance + 1, 16)
                        && !memcmp(buf + j + 18, avpriv_mjpeg_val_dc, 12)) {
                        default_huffman_tables |= 1 << 1;
                        j += 29;
                        dht_size -= 29;
                    } else {
                        j += dht_size;
                        dht_size = 0;
                    }
                    break;
                case 0x10:
                    if (   dht_size >= 179
                        && !memcmp(buf + j +  2, avpriv_mjpeg_bits_ac_luminance   + 1, 16)
                        && !memcmp(buf + j + 18, avpriv_mjpeg_val_ac_luminance, 162)) {
                        default_huffman_tables |= 1 << 2;
                        j += 179;
                        dht_size -= 179;
                    } else {
                        j += dht_size;
                        dht_size = 0;
                    }
                    break;
                case 0x11:
                    if (   dht_size >= 179
                        && !memcmp(buf + j +  2, avpriv_mjpeg_bits_ac_chrominance + 1, 16)
                        && !memcmp(buf + j + 18, avpriv_mjpeg_val_ac_chrominance, 162)) {
                        default_huffman_tables |= 1 << 3;
                        j += 179;
                        dht_size -= 179;
                    } else {
                        j += dht_size;
                        dht_size = 0;
                    }
                    break;
                default:
                    j += dht_size;
                    dht_size = 0;
                    continue;
            }
        } else if (marker == SOS) {
            /* SOS is last marker in the header */
            i = seg_end;
            found_sos = true;
            break;
        } else if (marker == DRI) {
            // DRI 段：Lr(2) = 4 | Ri(2)
            if (seg_len < 4) {
                av_log(s1, AV_LOG_ERROR, "Too short JPEG header. Aborted!\n");
                return;
            }
            // 有 restart marker：RTP type 加 64，每包携带 Restart Marker 头
            type |= 0x40;
            restart_interval = AV_RB16(&buf[i + 4]);
        }
        // APPn（JFIF/EXIF 等）、COM 及其它段：整段跳过
        i = seg_end;
    }
    if (!found_sos) {
        av_log(s1, AV_LOG_ERROR, "No SOS marker found. Aborted!\n");
        return;
    }
    if (default_huffman_tables && default_huffman_tables != 31) {
        av_log(s1, AV_LOG_ERROR,
               "RFC 2435 requires standard Huffman tables for jpeg\n");
        return;
    }
    if (nb_qtables && nb_qtables != 2)
        av_log(s1, AV_LOG_WARNING,
               "RFC 2435 suggests two quantization tables, %d provided\n",
               nb_qtables);

    // 有 DQT：Q=255，量化表随首包发送。无 DQT（缩略格式，表不在帧内）：没有表可发，Q=255 会被接收端拒收，
    // 改用 Q=50 —— 按 RFC 2435 附录 A 的缩放公式 Q=50 正好是标准量化表本身，即假设输入使用标准表
    uint8_t q = nb_qtables ? 255 : 50;
    if (!nb_qtables)
        av_log(s1, AV_LOG_WARNING,
               "No quantization tables in JPEG, assuming standard tables (Q=50)\n");

    /* skip JPEG header */
    // 此时 i 指向 SOS 段之后，即扫描数据起点；JFIF 头一概不发，由接收端重建
    buf  += i;
    size -= i;

    for (i = size - 2; i >= 0; i--) {
        if (buf[i] == 0xff && buf[i + 1] == EOI) {
            /* Remove the EOI marker */
            size = i;
            break;
        }
    }

    while (size > 0) {
        int hdr_size = 8;

        if (off == 0 && nb_qtables)
            hdr_size += 4 + 64 * nb_qtables;

        if (type & 0x40)
            hdr_size += 4;

        /* payload max in one packet */
        len = MIN(size, (int)getRtpInfo().getMaxSize() - hdr_size);

        /* marker bit is last packet in frame */
        auto rtp_packet = getRtpInfo().makeRtp(TrackVideo, nullptr, len + hdr_size, size == len, pts);
        p = rtp_packet->getPayload();

        /* set main header */
        // Type-specific=0 | Fragment Offset | Type | Q（255：量化表在首包带内传输；50：标准表）| Width | Height
        bytestream_put_byte(&p, 0);
        bytestream_put_be24(&p, off);
        bytestream_put_byte(&p, type);
        bytestream_put_byte(&p, q);
        bytestream_put_byte(&p, w);
        bytestream_put_byte(&p, h);

        /* set dri */
        // F=1 L=1 Restart Count=0x3FFF：表示本包不保证按 restart 区间对齐，接收端须按整帧重组
        if (type & 0x40) {
            bytestream_put_be16(&p, restart_interval);
            bytestream_put_byte(&p, 0xff);
            bytestream_put_byte(&p, 0xff);
        }

        if (off == 0 && nb_qtables) {
            /* set quantization tables header */
            // MBZ=0 | Precision=0（全部 8bit）| Length=64*n | 表数据
            bytestream_put_byte(&p, 0);
            bytestream_put_byte(&p, 0);
            bytestream_put_be16(&p, 64 * nb_qtables);

            for (i = 0; i < nb_qtables; i++)
                bytestream_put_buffer(&p, qtables[i], 64);
        }

        /* copy payload data */
        memcpy(p, buf, len);

        // output rtp packet
        RtpCodec::inputRtp(std::move(rtp_packet), false);

        buf  += len;
        size -= len;
        off  += len;
    }
    free(out);
}

////////////////////////////////////////////////////////////

JPEGRtpDecoder::JPEGRtpDecoder() {
    // frame 是 std::string 不能 memset，只清零 timestamp 之后的 POD 成员（含量化表缓存）
    memset(&_ctx.timestamp, 0, sizeof(_ctx) - offsetof(decltype(_ctx), timestamp));
}

using JPEGFrameImp = JPEGFrame<FrameFromBuffer<FrameFromPtr> >;

bool JPEGRtpDecoder::inputRtp(const RtpPacket::Ptr &rtp, bool) {
    auto payload = rtp->getPayload();
    auto size = rtp->getPayloadSize();
    auto stamp = rtp->getStamp();
    auto seq = rtp->getSeq();
    auto marker = rtp->getHeader()->mark;
    if (size <= 0) {
        // 无实际负载  [AUTO-TRANSLATED:305af48f]
        // No actual load
        return false;
    }

    uint8_t type;
    // 返回 0 表示收齐一帧：把重组好的 JFIF 数据 move 进 Buffer 构造帧，
    // dts = RTP 时间戳 / 90（90kHz -> 毫秒），pts 传 0 即与 dts 相同（JPEG 无 B 帧）
    if (0 == jpeg_parse_packet(nullptr, &_ctx, &stamp, payload, size, seq, marker ? RTP_FLAG_MARKER : 0, &type)) {
        auto buffer = std::make_shared<toolkit::BufferString>(std::move(_ctx.frame));
        auto frame = std::make_shared<JPEGFrameImp>(type, std::move(buffer), stamp / 90, 0);
        _ctx.frame.clear();
        RtpCodec::inputFrame(std::move(frame));
    }

    // 返回值语义为"是否 GOP 起点"，JPEG 每帧都是关键帧，这里统一返回 false
    return false;
}

////////////////////////////////////////////////////////////////////////

// 编码入口：整帧（从 SOI 起）交给 rtpSendJpeg 按标记段解析，APPn/COM 等段在那里逐段跳过；
// type 初值：帧若来自 JPEGFrame 则取其 pixType，否则默认 1（4:2:0）；SOF0 能判定采样格式时以 SOF0 为准
bool JPEGRtpEncoder::inputFrame(const Frame::Ptr &frame) {
    auto ptr = (uint8_t *)frame->data() + frame->prefixSize();
    auto len = frame->size() - frame->prefixSize();
    auto pts = frame->pts();
    auto type = 1;
    auto jpeg = dynamic_pointer_cast<JPEGFrameType>(frame);
    if (jpeg) {
        type = jpeg->pixType();
    }
    rtpSendJpeg(ptr, len, pts, type);
    return len > 0;
}
