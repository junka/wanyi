#include "jpeg.hpp"

#include <cmath>
#include <vector>

namespace agent::glasses {
namespace {

constexpr double kPi = 3.14159265358979323846;

const std::uint8_t kZigzag[64] = {
    0,  1,  8,  16, 9,  2,  3,  10, 17, 24, 32, 25, 18, 11, 4,  5,  12, 19, 26, 33, 40, 48,
    41, 34, 27, 20, 13, 6,  7,  14, 21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23,
    30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63};

const std::uint8_t kLumaQ[64] = {
    16, 11, 10, 16, 24,  40,  51,  61,  12, 12, 14, 19, 26,  58,  60,  55,
    14, 13, 16, 24, 40,  57,  69,  56,  14, 17, 22, 29, 51,  87,  80,  62,
    18, 22, 37, 56, 68,  109, 103, 77,  24, 35, 55, 64, 81,  104, 113, 92,
    49, 64, 78, 87, 103, 121, 120, 101, 72, 92, 95, 98, 112, 100, 103, 99};

const std::uint8_t kChromaQ[64] = {
    17, 18, 24, 47, 99, 99, 99, 99, 18, 21, 26, 66, 99, 99, 99, 99, 24, 26, 56, 99, 99, 99,
    99, 99, 47, 66, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99};

const std::uint8_t kDcLumaBits[16] = {0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0};
const std::uint8_t kDcChromaBits[16] = {0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0};
const std::uint8_t kDcValues[12] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};

const std::uint8_t kAcLumaBits[16] = {0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 0x7d};
const std::uint8_t kAcLumaValues[162] = {
    0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61,
    0x07, 0x22, 0x71, 0x14, 0x32, 0x81, 0x91, 0xa1, 0x08, 0x23, 0x42, 0xb1, 0xc1, 0x15, 0x52,
    0xd1, 0xf0, 0x24, 0x33, 0x62, 0x72, 0x82, 0x09, 0x0a, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x25,
    0x26, 0x27, 0x28, 0x29, 0x2a, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45,
    0x46, 0x47, 0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64,
    0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x83,
    0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99,
    0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6,
    0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3,
    0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe1, 0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8,
    0xe9, 0xea, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa};

const std::uint8_t kAcChromaBits[16] = {0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 0x77};
const std::uint8_t kAcChromaValues[162] = {
    0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61,
    0x71, 0x13, 0x22, 0x32, 0x81, 0x08, 0x14, 0x42, 0x91, 0xa1, 0xb1, 0xc1, 0x09, 0x23, 0x33,
    0x52, 0xf0, 0x15, 0x62, 0x72, 0xd1, 0x0a, 0x16, 0x24, 0x34, 0xe1, 0x25, 0xf1, 0x17, 0x18,
    0x19, 0x1a, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44,
    0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63,
    0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a,
    0x82, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97,
    0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4,
    0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca,
    0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7,
    0xe8, 0xe9, 0xea, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa};

struct Huffman {
    std::uint16_t code[256] = {};
    std::uint8_t length[256] = {};
};

Huffman build(const std::uint8_t bits[16], const std::uint8_t* values) {
    Huffman table;
    std::uint16_t code = 0;
    int k = 0;
    for (int len = 1; len <= 16; ++len) {
        for (int i = 0; i < bits[len - 1]; ++i) {
            table.code[values[k]] = code++;
            table.length[values[k]] = static_cast<std::uint8_t>(len);
            ++k;
        }
        code = static_cast<std::uint16_t>(code << 1);
    }
    return table;
}

class BitWriter {
public:
    explicit BitWriter(std::string& out) : out_(out) {}
    void put(std::uint32_t bits, int count) {
        for (int i = count - 1; i >= 0; --i) {
            buffer_ = static_cast<std::uint8_t>((buffer_ << 1) | ((bits >> i) & 1));
            if (++filled_ == 8) {
                emit();
            }
        }
    }
    void flush() {
        while (filled_ != 0) {
            put(1, 1);  // Pad with ones.
        }
    }

private:
    void emit() {
        out_ += static_cast<char>(buffer_);
        if (buffer_ == 0xFF) {
            out_ += '\0';  // Byte stuffing.
        }
        buffer_ = 0;
        filled_ = 0;
    }
    std::string& out_;
    std::uint8_t buffer_ = 0;
    int filled_ = 0;
};

void put16(std::string& out, int value) {
    out += static_cast<char>((value >> 8) & 0xFF);
    out += static_cast<char>(value & 0xFF);
}

void scale_table(const std::uint8_t base[64], int quality, std::uint8_t out[64]) {
    const int scale = quality < 50 ? 5000 / quality : 200 - quality * 2;
    for (int i = 0; i < 64; ++i) {
        int v = (base[i] * scale + 50) / 100;
        out[i] = static_cast<std::uint8_t>(v < 1 ? 1 : v > 255 ? 255 : v);
    }
}

void write_dht(std::string& out, int cls_id, const std::uint8_t bits[16], const std::uint8_t* values,
               int count) {
    out += "\xFF\xC4";
    put16(out, 2 + 1 + 16 + count);
    out += static_cast<char>(cls_id);
    for (int i = 0; i < 16; ++i) out += static_cast<char>(bits[i]);
    for (int i = 0; i < count; ++i) out += static_cast<char>(values[i]);
}

struct Tables {
    double cosine[8][8];
    Huffman dc_luma, dc_chroma, ac_luma, ac_chroma;
    Tables() {
        for (int u = 0; u < 8; ++u) {
            for (int x = 0; x < 8; ++x) {
                const double c = u == 0 ? std::sqrt(0.5) : 1.0;
                cosine[u][x] = 0.5 * c * std::cos((2 * x + 1) * u * kPi / 16.0);
            }
        }
        dc_luma = build(kDcLumaBits, kDcValues);
        dc_chroma = build(kDcChromaBits, kDcValues);
        ac_luma = build(kAcLumaBits, kAcLumaValues);
        ac_chroma = build(kAcChromaBits, kAcChromaValues);
    }
};

const Tables& tables() {
    static const Tables t;
    return t;
}

int category(int value) {
    int v = value < 0 ? -value : value;
    int bits = 0;
    while (v != 0) {
        ++bits;
        v >>= 1;
    }
    return bits;
}

void encode_block(BitWriter& bits, const float block[64], const std::uint8_t q[64], int& prev_dc,
                  const Huffman& dc, const Huffman& ac) {
    const Tables& t = tables();
    double rows[64];
    for (int y = 0; y < 8; ++y) {
        for (int u = 0; u < 8; ++u) {
            double s = 0;
            for (int x = 0; x < 8; ++x) s += block[y * 8 + x] * t.cosine[u][x];
            rows[y * 8 + u] = s;
        }
    }
    int coef[64];
    for (int v = 0; v < 8; ++v) {
        for (int u = 0; u < 8; ++u) {
            double s = 0;
            for (int y = 0; y < 8; ++y) s += rows[y * 8 + u] * t.cosine[v][y];
            const int index = v * 8 + u;
            coef[index] = static_cast<int>(std::lround(s / q[index]));
        }
    }
    // DC difference.
    const int diff = coef[0] - prev_dc;
    prev_dc = coef[0];
    int cat = category(diff);
    bits.put(dc.code[cat], dc.length[cat]);
    if (cat != 0) {
        bits.put(static_cast<std::uint32_t>(diff < 0 ? diff + (1 << cat) - 1 : diff), cat);
    }
    // AC run lengths in zigzag order.
    int run = 0;
    for (int k = 1; k < 64; ++k) {
        const int value = coef[kZigzag[k]];
        if (value == 0) {
            ++run;
            continue;
        }
        while (run >= 16) {
            bits.put(ac.code[0xF0], ac.length[0xF0]);
            run -= 16;
        }
        cat = category(value);
        const int symbol = (run << 4) | cat;
        bits.put(ac.code[symbol], ac.length[symbol]);
        bits.put(static_cast<std::uint32_t>(value < 0 ? value + (1 << cat) - 1 : value), cat);
        run = 0;
    }
    if (run > 0) {
        bits.put(ac.code[0x00], ac.length[0x00]);  // EOB
    }
}

std::string encode(const std::uint8_t* pixels, int width, int height, int quality, bool color) {
    if (pixels == nullptr || width <= 0 || height <= 0 || width > 65535 || height > 65535) {
        return {};
    }
    quality = quality < 1 ? 1 : quality > 100 ? 100 : quality;
    std::uint8_t q_luma[64];
    std::uint8_t q_chroma[64];
    scale_table(kLumaQ, quality, q_luma);
    scale_table(kChromaQ, quality, q_chroma);
    const int components = color ? 3 : 1;

    std::string out;
    out.reserve(static_cast<std::size_t>(width) * static_cast<std::size_t>(height) / 4 + 1024);
    out += "\xFF\xD8";
    out += "\xFF\xE0";
    put16(out, 16);
    out += std::string("JFIF\0", 5);
    out += "\x01\x01";
    out += '\0';
    put16(out, 1);
    put16(out, 1);
    out += std::string("\0\0", 2);
    for (int table = 0; table < components && table < 2; ++table) {
        out += "\xFF\xDB";
        put16(out, 67);
        out += static_cast<char>(table);
        const std::uint8_t* q = table == 0 ? q_luma : q_chroma;
        for (int i = 0; i < 64; ++i) out += static_cast<char>(q[kZigzag[i]]);
    }
    out += "\xFF\xC0";
    put16(out, 8 + 3 * components);
    out += '\x08';
    put16(out, height);
    put16(out, width);
    out += static_cast<char>(components);
    for (int c = 0; c < components; ++c) {
        out += static_cast<char>(c + 1);
        out += '\x11';
        out += static_cast<char>(c == 0 ? 0 : 1);
    }
    write_dht(out, 0x00, kDcLumaBits, kDcValues, 12);
    write_dht(out, 0x10, kAcLumaBits, kAcLumaValues, 162);
    if (color) {
        write_dht(out, 0x01, kDcChromaBits, kDcValues, 12);
        write_dht(out, 0x11, kAcChromaBits, kAcChromaValues, 162);
    }
    out += "\xFF\xDA";
    put16(out, 6 + 2 * components);
    out += static_cast<char>(components);
    for (int c = 0; c < components; ++c) {
        out += static_cast<char>(c + 1);
        out += static_cast<char>(c == 0 ? 0x00 : 0x11);
    }
    out += std::string("\x00\x3F\x00", 3);

    const Tables& t = tables();
    BitWriter bits(out);
    int prev[3] = {0, 0, 0};
    float block[3][64];
    for (int by = 0; by < height; by += 8) {
        for (int bx = 0; bx < width; bx += 8) {
            for (int y = 0; y < 8; ++y) {
                const int py = by + y < height ? by + y : height - 1;
                for (int x = 0; x < 8; ++x) {
                    const int px = bx + x < width ? bx + x : width - 1;
                    const std::size_t i = static_cast<std::size_t>(py) * width + px;
                    if (color) {
                        const float r = pixels[i * 3];
                        const float g = pixels[i * 3 + 1];
                        const float b = pixels[i * 3 + 2];
                        block[0][y * 8 + x] = 0.299f * r + 0.587f * g + 0.114f * b - 128.f;
                        block[1][y * 8 + x] = -0.168736f * r - 0.331264f * g + 0.5f * b;
                        block[2][y * 8 + x] = 0.5f * r - 0.418688f * g - 0.081312f * b;
                    } else {
                        block[0][y * 8 + x] = static_cast<float>(pixels[i]) - 128.f;
                    }
                }
            }
            encode_block(bits, block[0], q_luma, prev[0], t.dc_luma, t.ac_luma);
            if (color) {
                encode_block(bits, block[1], q_chroma, prev[1], t.dc_chroma, t.ac_chroma);
                encode_block(bits, block[2], q_chroma, prev[2], t.dc_chroma, t.ac_chroma);
            }
        }
    }
    bits.flush();
    out += "\xFF\xD9";
    return out;
}

}  // namespace

std::string base64_encode(const std::string& bytes) {
    static const char kAlphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((bytes.size() + 2) / 3 * 4);
    std::size_t i = 0;
    for (; i + 2 < bytes.size(); i += 3) {
        const unsigned v = (static_cast<unsigned char>(bytes[i]) << 16) |
                           (static_cast<unsigned char>(bytes[i + 1]) << 8) |
                           static_cast<unsigned char>(bytes[i + 2]);
        out += kAlphabet[(v >> 18) & 63];
        out += kAlphabet[(v >> 12) & 63];
        out += kAlphabet[(v >> 6) & 63];
        out += kAlphabet[v & 63];
    }
    if (i < bytes.size()) {
        unsigned v = static_cast<unsigned char>(bytes[i]) << 16;
        if (i + 1 < bytes.size()) v |= static_cast<unsigned char>(bytes[i + 1]) << 8;
        out += kAlphabet[(v >> 18) & 63];
        out += kAlphabet[(v >> 12) & 63];
        out += i + 1 < bytes.size() ? kAlphabet[(v >> 6) & 63] : '=';
        out += '=';
    }
    return out;
}

std::string encode_jpeg(const std::uint8_t* rgb, int width, int height, int quality) {
    return encode(rgb, width, height, quality, true);
}

std::string encode_jpeg_gray(const std::uint8_t* gray, int width, int height, int quality) {
    return encode(gray, width, height, quality, false);
}

}  // namespace agent::glasses
