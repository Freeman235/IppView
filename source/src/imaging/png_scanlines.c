#include "png_scanlines.h"

#include <process.h>
#include <io.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include <zlib.h>
#include <intrin.h>
#if defined(_M_X64)
#include <emmintrin.h>
#endif

enum { inflateBandRows = 32, inputBytes = 128 * 1024 };

// Save the inflater state and the reconstructed row at the same band boundary.
C_ASSERT(pngRestartRows % inflateBandRows == 0);

// DEFLATE and PNG prediction have separate histories. Keep an inflater and
// the previous reconstructed scanline for the same row boundary.
struct PngRestart {
    z_stream stream;
    uint8_t* data;
    unsigned size;
    int packed;
};

struct PngRowIndex {
    struct PngRestart* restarts;
    uint8_t* prior;
    unsigned capacity, size, stride, height, channels;
    unsigned saved, rows;
    unsigned pack_budget;
    uint32_t small_rgb[125];
    int failed;
};

// A dense or very large source keeps its original DEFLATE representation.
// Extra bytes for faster replay are shared across all bands, never per band.
static unsigned pack_budget(const struct PngIndexLayout* layout) {
    const uint64_t pixels = (uint64_t)layout->width * layout->height;
    if (layout->deflate_only || layout->channels != 4 || layout->width < 256 || layout->file_bytes > pixels ||
        layout->file_bytes > (96u << 20)) return 0;
    return pixels / 2 < (20u << 20) ? (unsigned)(pixels / 2) : (20u << 20);
}

size_t ippview_png_index_bytes(const struct PngIndexLayout* layout) {
    if (!layout->width || layout->width > 16384 || !layout->height || layout->height > 1048576 ||
        (layout->channels != 3 && layout->channels != 4) || !layout->file_bytes || layout->file_bytes > UINT32_MAX) return 0;
    const size_t count = (layout->height + pngRestartRows - 1) / pngRestartRows;
    // Allow 64 KiB per inflater for the 32 KiB history, decode tables and state.
    return sizeof(struct PngRowIndex) + (size_t)layout->file_bytes + pack_budget(layout) +
           count * (sizeof(struct PngRestart) + layout->width * layout->channels + 65536);
}

void ippview_release_png_index(struct PngRowIndex* index) {
    if (!index) return;
    for (unsigned i = 0; i < index->saved; ++i) {
        struct PngRestart* point = &index->restarts[i];
        if (!point->packed) inflateEnd(&point->stream);
        free(point->data);
    }
    free(index->restarts);
    free(index->prior);
    free(index);
}

struct PngRowIndex* ippview_create_png_index(const struct PngIndexLayout* layout) {
    if (!ippview_png_index_bytes(layout)) return NULL;
    struct PngRowIndex* index = calloc(1, sizeof(*index));
    if (!index) return NULL;
    index->capacity = (unsigned)layout->file_bytes;
    index->channels = layout->channels;
    index->stride = layout->width * layout->channels + 1;
    index->height = layout->height;
    const unsigned count = (layout->height + pngRestartRows - 1) / pngRestartRows;
    index->restarts = calloc(count, sizeof(*index->restarts));
    index->prior = malloc((size_t)count * (index->stride - 1));
    index->pack_budget = pack_budget(layout);
    for (unsigned t = 0; t < 125; ++t) {
        const unsigned r = (t % 5 - 2) & 255, g = (t / 5 % 5 - 2) & 255, b = (t / 25 - 2) & 255;
        index->small_rgb[t] = r | (g << 8) | (b << 16);
    }
    if (!index->restarts || !index->prior) {
        ippview_release_png_index(index);
        return NULL;
    }
    return index;
}

int ippview_png_index_complete(const struct PngRowIndex* index) {
    return index && !index->failed && index->rows == index->height &&
           index->saved == (index->height + pngRestartRows - 1) / pngRestartRows;
}

struct PngScanlines {
    HANDLE stop, thread, free_slots[2], ready_slots[2];
    HANDLE file;
    uint8_t read_buffer[inputBytes];
    uint8_t* bands[2];
    uint8_t* previous;
    unsigned pending, stride, height, row, channels;
    unsigned read_offset, read_size;
    uLong crc;
    int end;
    struct PngRowIndex* index;
    uint8_t* packed;
    unsigned packed_size, packed_capacity, packed_blocks;
};

int ippview_indexing_png(const struct PngScanlines* reader) {
    return reader && reader->index;
}

static uint32_t be32(const uint8_t* p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static int checked_chunk(const uint8_t* chunk, unsigned length) {
    return crc32(0, chunk + 4, length + 4) == be32(chunk + 8 + length);
}

static unsigned bytes_available(struct PngScanlines* reader) {
    if (reader->read_offset == reader->read_size) {
        DWORD got = 0;
        if ((reader->stop && WaitForSingleObject(reader->stop, 0) != WAIT_TIMEOUT) ||
            !ReadFile(reader->file, reader->read_buffer, sizeof(reader->read_buffer), &got, NULL) || !got) return 0;
        reader->read_offset = 0;
        reader->read_size = got;
    }
    return reader->read_size - reader->read_offset;
}

static DWORD read_bytes(struct PngScanlines* reader, void* buffer, DWORD size) {
    DWORD total = 0;
    while (total < size) {
        const unsigned available = bytes_available(reader);
        if (!available) break;
        const unsigned count = size - total < available ? size - total : available;
        memcpy((uint8_t*)buffer + total, reader->read_buffer + reader->read_offset, count);
        reader->read_offset += count;
        total += count;
    }
    return total;
}

// Libpng has already interpreted the metadata. Require the same dimensions
// and untransformed sample layout, and independently verify the chunk CRCs.
static int start_idat(struct PngScanlines* reader, unsigned width, unsigned height, int allow_metadata) {
    static const uint8_t signature[] = {137, 80, 78, 71, 13, 10, 26, 10};
    const uint8_t format[] = {8, reader->channels == 3 ? 2 : 6, 0, 0, 0};
    uint8_t file[41];
    if (read_bytes(reader, file, sizeof(file)) != sizeof(file) ||
        memcmp(file, signature, sizeof(signature)) || be32(file + 8) != 13 ||
        memcmp(file + 12, "IHDR", 4) || be32(file + 16) != width || be32(file + 20) != height ||
        memcmp(file + 24, format, sizeof(format)) || !checked_chunk(file + 8, 13)) return 0;
    uint8_t* chunk = file + 33;
    unsigned budget = allow_metadata ? 4u << 20 : 0;
    for (;;) {
        unsigned length = be32(chunk);
        uLong crc = crc32(0, chunk + 4, 4);
        if (!memcmp(chunk + 4, "IDAT", 4)) {
            reader->crc = crc;
            reader->pending = length;
            return length <= 0x7fffffffu;
        }
        static const char allowed[][5] = {"sRGB", "cHRM", "gAMA", "iCCP", "pHYs", "eXIf", "tIME",
                                          "tEXt", "zTXt", "iTXt", "bKGD", "sBIT", "cICP"};
        unsigned i = 0;
        while (i < ARRAYSIZE(allowed) && memcmp(chunk + 4, allowed[i], 4)) ++i;
        if (i == ARRAYSIZE(allowed) || budget < 12 || length > budget - 12) return 0;
        budget -= length + 12;
        while (length) {
            const unsigned available = bytes_available(reader);
            if (!available) return 0;
            const unsigned count = length < available ? length : available;
            crc = crc32(crc, reader->read_buffer + reader->read_offset, count);
            reader->read_offset += count;
            length -= count;
        }
        uint8_t expected[4];
        if (read_bytes(reader, expected, 4) != 4 || be32(expected) != crc || read_bytes(reader, chunk, 8) != 8) return 0;
    }
}

static int refill_idat(struct PngScanlines* reader, z_stream* stream) {
    while (!reader->pending && !reader->end) {
        uint8_t boundary[12];
        if (read_bytes(reader, boundary, sizeof(boundary)) != sizeof(boundary) || be32(boundary) != reader->crc) return 0;
        reader->pending = be32(boundary + 4);
        if (!memcmp(boundary + 8, "IDAT", 4) && reader->pending <= 0x7fffffffu) {
            reader->crc = crc32(0, boundary + 8, 4);
        } else {
            uint8_t trailer[5];
            if (reader->pending || memcmp(boundary + 8, "IEND", 4) ||
                read_bytes(reader, trailer, sizeof(trailer)) != 4 ||
                be32(trailer) != crc32(0, boundary + 8, 4)) return 0;
            reader->end = 1;
        }
    }
    if (reader->end) return 1;
    const unsigned available = bytes_available(reader);
    if (!available) return 0;
    const unsigned count = reader->pending < available ? reader->pending : available;
    stream->next_in = reader->read_buffer + reader->read_offset;
    reader->crc = crc32(reader->crc, stream->next_in, count);
    reader->read_offset += count;
    reader->pending -= count;
    stream->avail_in = count;
    return 1;
}

static unsigned __stdcall inflate_png_bands(void* context) {
    struct PngScanlines* reader = context;
    z_stream stream = {0};
    if (inflateInit(&stream) != Z_OK) return 0;
    int status = Z_OK;
    uint8_t* input = NULL;
    unsigned capacity = 0, used = 0;
    for (unsigned y = 0, slot = 0; y < reader->height; slot ^= 1) {
        const HANDLE gate[] = {reader->stop, reader->free_slots[slot]};
        if (WaitForMultipleObjects(2, gate, FALSE, INFINITE) != WAIT_OBJECT_0 + 1) break;
        const unsigned remaining = reader->height - y;
        const unsigned rows = remaining < inflateBandRows ? remaining : inflateBandRows;
        const unsigned bytes = rows * reader->stride;
        struct PngRowIndex* index = reader->index;
        if (index && !index->failed && y % pngRestartRows == 0) {
            struct PngRestart* point = &index->restarts[index->saved];
            used = 0;
            if (inflateCopy(&point->stream, &stream) != Z_OK) index->failed = 1;
            else {
                // Neither of the producer's reusable buffers belongs to the index.
                point->stream.next_in = NULL;
                point->stream.next_out = NULL;
                ++index->saved;
            }
        }
        stream.next_out = reader->bands[slot];
        stream.avail_out = bytes;
        while (stream.avail_out && status == Z_OK) {
            if (!stream.avail_in && !refill_idat(reader, &stream)) break;
            const uint8_t* start = stream.next_in;
            const unsigned available = stream.avail_in;
            status = inflate(&stream, Z_NO_FLUSH);
            if (index && !index->failed) {
                // Retain only bytes consumed by this block. The next inflater
                // clone already owns any buffered bits from the last byte.
                const unsigned count = available - stream.avail_in;
                if (count > index->capacity - index->size) index->failed = 1;
                else if (count) {
                    if (used + count > capacity) {
                        const unsigned limit = index->capacity - index->size + used;
                        const uint64_t expanded = capacity ? (uint64_t)capacity * 2 : inputBytes;
                        const unsigned target = expanded > limit ? limit : (unsigned)expanded;
                        uint8_t* next = realloc(input, target);
                        if (!next) { index->failed = 1; continue; }
                        input = next;
                        capacity = target;
                    }
                    memcpy(input + used, start, count);
                    used += count;
                    index->size += count;
                }
            }
        }
        if (stream.avail_out) break;
        y += rows;
        if (y == reader->height) {
            uint8_t extra;
            stream.next_out = &extra;
            stream.avail_out = 1;
            while (status == Z_OK && stream.avail_out) {
                if (!stream.avail_in && !refill_idat(reader, &stream)) break;
                status = inflate(&stream, Z_NO_FLUSH);
            }
            if (status != Z_STREAM_END || !stream.avail_out || stream.avail_in || reader->pending ||
                !refill_idat(reader, &stream) || !reader->end) break;
        } else if (status != Z_OK) break;
        if (index && !index->failed && (y == reader->height || y % pngRestartRows == 0)) {
            struct PngRestart* point = &index->restarts[index->saved - 1];
            // Transfer the band instead of holding a duplicate allocation for
            // highly uneven IDAT streams. Keep input for cleanup if shrinking fails.
            point->data = realloc(input, used ? used : 1);
            if (!point->data) index->failed = 1;
            else {
                point->size = used;
                input = NULL;
                capacity = 0;
            }
        }
        SetEvent(reader->ready_slots[slot]);
    }
    free(input);
    inflateEnd(&stream);
    return 0;
}

void ippview_close_png_scanlines(struct PngScanlines* reader) {
    if (!reader) return;
    if (reader->thread) {
        SetEvent(reader->stop);
        WaitForSingleObject(reader->thread, INFINITE);
        CloseHandle(reader->thread);
    }
    if (reader->stop) CloseHandle(reader->stop);
    for (unsigned i = 0; i < 2; ++i) {
        if (reader->free_slots[i]) CloseHandle(reader->free_slots[i]);
        if (reader->ready_slots[i]) CloseHandle(reader->ready_slots[i]);
        free(reader->bands[i]);
    }
    free(reader->previous);
    free(reader->packed);
    if (reader->file != INVALID_HANDLE_VALUE) CloseHandle(reader->file);
    free(reader);
}

unsigned ippview_png_processors(void) {
    DWORD_PTR cores, system;
    if (!GetProcessAffinityMask(GetCurrentProcess(), &cores, &system) || !cores)
        return GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    unsigned count = 0;
    for (; cores; cores &= cores - 1) ++count;
    return count;
}

struct PngScanlines* ippview_start_png_scanlines(FILE* file, unsigned width, unsigned height, unsigned channels,
                                                int (*cancelled)(void*), void* context, PngBeginIndex begin_index) {
    if (!file || width > 16384 || (channels != 3 && channels != 4) ||
        (uint64_t)width * height * 4 < (64u << 20) || (!begin_index && ippview_png_processors() <= 4)) return NULL;
    if (cancelled && cancelled(context)) return NULL;
    const intptr_t original = _get_osfhandle(_fileno(file));
    if (original == -1) return NULL;
    struct PngScanlines* reader = calloc(1, sizeof(*reader));
    if (!reader) return NULL;
    reader->file = ReOpenFile((HANDLE)original, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              FILE_FLAG_SEQUENTIAL_SCAN);
    reader->channels = channels;
    if (reader->file == INVALID_HANDLE_VALUE || !start_idat(reader, width, height, begin_index != NULL)) goto failure;
    reader->stride = width * channels + 1;
    reader->height = height;
    reader->previous = calloc(width, channels);
    reader->stop = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!reader->previous || !reader->stop) goto failure;
    for (unsigned i = 0; i < 2; ++i) {
        reader->bands[i] = malloc((size_t)reader->stride * inflateBandRows);
        reader->free_slots[i] = CreateEventW(NULL, FALSE, TRUE, NULL);
        reader->ready_slots[i] = CreateEventW(NULL, FALSE, FALSE, NULL);
        if (!reader->bands[i] || !reader->free_slots[i] || !reader->ready_slots[i]) goto failure;
    }
    LARGE_INTEGER size;
    if (begin_index && GetFileSizeEx(reader->file, &size) && size.QuadPart > 0) {
        const struct PngIndexLayout layout = {width, height, channels, (uint64_t)size.QuadPart, 0};
        reader->index = begin_index(context, &layout);
        if (reader->index && reader->index->pack_budget) {
            reader->packed_capacity = width * pngRestartRows * 2;
            reader->packed = malloc(reader->packed_capacity);
        }
    }
    reader->thread = (HANDLE)_beginthreadex(NULL, 0, inflate_png_bands, reader, 0, NULL);
    if (reader->thread) return reader;
failure:
    ippview_close_png_scanlines(reader);
    return NULL;
}

#if defined(_M_X64)
static __inline __m128i png_load_pixel(const uint8_t* p) {
    int value;
    memcpy(&value, p, 4);
    return _mm_cvtsi32_si128(value);
}

static __inline void png_save_pixel(uint8_t* p, __m128i pixel) {
    int value = _mm_cvtsi128_si32(pixel);
    memcpy(p, &value, 4);
}

static __inline __m128i absolute_words(__m128i v) {
    return _mm_max_epi16(v, _mm_sub_epi16(_mm_setzero_si128(), v));
}

static void unfilter_paeth(uint8_t* row, const uint8_t* prior, unsigned bytes) {
    const __m128i zero = _mm_setzero_si128();
    __m128i left = zero, upper_left = zero;
    for (unsigned x = 0; x < bytes; x += 4) {
        const __m128i above = _mm_unpacklo_epi8(png_load_pixel(prior + x), zero);
        const __m128i a = _mm_sub_epi16(above, upper_left);
        const __m128i b = _mm_sub_epi16(left, upper_left);
        const __m128i da = absolute_words(a);
        const __m128i db = absolute_words(b);
        const __m128i dc = absolute_words(_mm_add_epi16(a, b));
        const __m128i choose_c = _mm_cmpgt_epi16(_mm_min_epi16(da, db), dc);
        const __m128i choose_b = _mm_cmpgt_epi16(da, db);
        const __m128i ab = _mm_or_si128(_mm_and_si128(choose_b, above), _mm_andnot_si128(choose_b, left));
        const __m128i prediction = _mm_or_si128(_mm_and_si128(choose_c, upper_left), _mm_andnot_si128(choose_c, ab));
        const __m128i pixel = _mm_add_epi8(png_load_pixel(row + x), _mm_packus_epi16(prediction, zero));
        png_save_pixel(row + x, pixel);
        left = _mm_unpacklo_epi8(pixel, zero);
        upper_left = above;
    }
}
#endif

static int unfilter(uint8_t* row, const uint8_t* prior, unsigned bytes, unsigned filter, unsigned channels) {
    unsigned x = 0;
    switch (filter) {
    case 0: return 1;
    case 1:
#if defined(_M_X64)
        if (channels == 4) {
            __m128i carry = _mm_setzero_si128();
            for (; bytes - x >= 16; x += 16) {
                __m128i values = _mm_loadu_si128((const __m128i*)(row + x));
                values = _mm_add_epi8(values, _mm_slli_si128(values, 4));
                values = _mm_add_epi8(values, _mm_slli_si128(values, 8));
                values = _mm_add_epi8(values, carry);
                _mm_storeu_si128((__m128i*)(row + x), values);
                carry = _mm_shuffle_epi32(values, _MM_SHUFFLE(3, 3, 3, 3));
            }
        }
#endif
        if (x < channels) x = channels;
        for (; x < bytes; ++x) row[x] += row[x - channels];
        return 1;
    case 2:
#if defined(_M_X64)
        for (; bytes - x >= 16; x += 16) {
            const __m128i data = _mm_loadu_si128((const __m128i*)(row + x));
            const __m128i above = _mm_loadu_si128((const __m128i*)(prior + x));
            _mm_storeu_si128((__m128i*)(row + x), _mm_add_epi8(data, above));
        }
#endif
        for (; x < bytes; ++x) row[x] += prior[x];
        return 1;
    case 3:
#if defined(_M_X64)
        if (channels == 4) {
            const __m128i one = _mm_set1_epi8(1);
            __m128i left = _mm_setzero_si128();
            for (; x < bytes; x += 4) {
                const __m128i above = png_load_pixel(prior + x);
                const __m128i rounded = _mm_avg_epu8(left, above);
                const __m128i correction = _mm_and_si128(_mm_xor_si128(left, above), one);
                left = _mm_add_epi8(png_load_pixel(row + x), _mm_sub_epi8(rounded, correction));
                png_save_pixel(row + x, left);
            }
            return 1;
        }
#endif
        for (; x < channels; ++x) row[x] += prior[x] / 2;
        for (; x < bytes; ++x) row[x] += (prior[x] + row[x - channels]) / 2;
        return 1;
    case 4:
#if defined(_M_X64)
        if (channels == 4) {
            unfilter_paeth(row, prior, bytes);
            return 1;
        }
#endif
        for (; x < channels; ++x) row[x] += prior[x];
        for (; x < bytes; ++x) {
            const int a = row[x - channels], b = prior[x], c = prior[x - channels];
            const int da = abs(b - c), db = abs(a - c), dc = abs(b + a - 2 * c);
            row[x] = (uint8_t)(row[x] + (da <= db && da <= dc ? a : db <= dc ? b : c));
        }
        return 1;
    default: return 0;
    }
}

static void copy_rgba(uint8_t* dest, const uint8_t* src, unsigned width, unsigned channels) {
    if (channels == 4) {
        memcpy(dest, src, width * 4);
        return;
    }
    for (unsigned x = 0; x < width; ++x, src += 3, dest += 4) {
        memcpy(dest, src, 3);
        dest[3] = 255;
    }
}

// Private, lossless row representation. Each tile starts on a 32-pixel mask.
// A set bit carries an RGBA difference from the same pixel one row above.
// With unchanged alpha, small RGB differences use one base-5 digit per
// channel in one byte, or three five-bit components in two bytes.
enum { tileWidth = 512, rgbLiteral = 125, rgbaLiteral = 126 };

static uint8_t* encode_deltas(uint8_t* out, const uint8_t* row, const uint8_t* prior, unsigned width) {
    while (width >= 32) {
        uint32_t values[32], mask = 0;
#if defined(_M_X64)
        for (unsigned i = 0; i < 32; i += 4) {
            const __m128i a = _mm_loadu_si128((const __m128i*)(row + i * 4));
            const __m128i b = _mm_loadu_si128((const __m128i*)(prior + i * 4));
            _mm_storeu_si128((__m128i*)(values + i), _mm_sub_epi8(a, b));
            const __m128i same = _mm_cmpeq_epi32(a, b);
            mask |= (unsigned)_mm_movemask_ps(_mm_castsi128_ps(same)) << i;
        }
        mask = ~mask;
#else
        for (unsigned i = 0; i < 32; ++i) {
            for (unsigned j = i * 4; j < i * 4 + 4; ++j) ((uint8_t*)values)[j] = (uint8_t)(row[j] - prior[j]);
            if (values[i]) mask |= 1u << i;
        }
#endif
        memcpy(out, &mask, 4);
        out += 4;
        while (mask) {
            unsigned long i;
            _BitScanForward(&i, mask);
            mask &= mask - 1;
            const uint32_t v = values[i];
            const unsigned r = (v + 2) & 255, g = ((v >> 8) + 2) & 255, b = ((v >> 16) + 2) & 255;
            if (r < 5 && g < 5 && b < 5 && !(v >> 24)) {
                *out++ = (uint8_t)(r + g * 5 + b * 25);
            } else if (!((((v & 0x7f7f7f) + 0x101010) ^ (v & 0xff808080u)) & 0xffe0e0e0u)) {
                // Bias by 16 without carries across bytes. RGB must fit 0..31 and alpha must be zero.
                const unsigned code = ((r + 14) & 31) | (((g + 14) & 31) << 5) | (((b + 14) & 31) << 10);
                *out++ = (uint8_t)(128 | (code >> 8));
                *out++ = (uint8_t)code;
            } else {
                const unsigned channels = (v >> 24) ? 4 : 3;
                *out++ = channels == 4 ? rgbaLiteral : rgbLiteral;
                memcpy(out, &v, channels);
                out += channels;
            }
        }
        row += 128;
        prior += 128;
        width -= 32;
    }
    memcpy(out, row, width * 4);
    return out + width * 4;
}

static void pack_scanline(struct PngScanlines* reader, const uint8_t* row, const uint8_t* prior) {
    struct PngRowIndex* index = reader->index;
    const unsigned y = reader->row, line = y % pngRestartRows;
    const unsigned width = reader->stride / 4, tiles = (width + tileWidth - 1) / tileWidth;
    if (!line) {
        const unsigned remaining = reader->height - y;
        const unsigned rows = remaining < pngRestartRows ? remaining : pngRestartRows;
        reader->packed_size = tiles * rows * sizeof(uint32_t);
    }
    // A literal needs at most five bytes, plus one mask bit per pixel.
    if (!reader->packed_size || reader->packed_size + width * 6 > reader->packed_capacity) {
        reader->packed_size = 0;
        return;
    }
    uint32_t* offsets = (uint32_t*)reader->packed + line * tiles;
    uint8_t* out = reader->packed + reader->packed_size;
    for (unsigned x = 0; x < width; x += tileWidth) {
        const unsigned count = width - x < tileWidth ? width - x : tileWidth;
        *offsets++ = (unsigned)(out - reader->packed);
        if (line) out = encode_deltas(out, row + x * 4, prior + x * 4, count);
        else {
            memcpy(out, row + x * 4, count * 4);
            out += count * 4;
        }
    }
    reader->packed_size = (unsigned)(out - reader->packed);
    if (line + 1 != pngRestartRows && y + 1 != reader->height) return;
    // The producer publishes the last inflate band only after it has finished
    // saving the compressed input. Only this thread touches the completed block.
    struct PngRestart* point = &index->restarts[y / pngRestartRows];
    if (!point->data || reader->packed_size > point->size + index->pack_budget) return;
    uint8_t* data = malloc(reader->packed_size);
    if (!data) return;
    memcpy(data, reader->packed, reader->packed_size);
    if (reader->packed_size > point->size) index->pack_budget -= reader->packed_size - point->size;
    free(point->data);
    inflateEnd(&point->stream);
    point->data = data;
    point->size = reader->packed_size;
    point->packed = 1;
    ++reader->packed_blocks;
    if (y + 1 == reader->height && reader->packed_blocks == index->saved) {
        free(index->prior);
        index->prior = NULL;
    }
}

static void decode_deltas(const uint32_t* small_rgb, const uint8_t* src, uint8_t* row, unsigned width) {
    while (width >= 32) {
        uint32_t mask;
        memcpy(&mask, src, 4);
        src += 4;
        while (mask) {
            unsigned long i;
            _BitScanForward(&i, mask);
            mask &= mask - 1;
            const unsigned tag = *src++;
            uint32_t value = 0;
            if (tag < rgbLiteral) value = small_rgb[tag];
            else if (tag >= 128) {
                const unsigned code = ((tag & 127) << 8) | *src++;
                value = (((code & 31) - 16) & 255) | (((((code >> 5) & 31) - 16) & 255) << 8) |
                        ((((code >> 10) - 16) & 255) << 16);
            } else {
                const unsigned channels = tag == rgbLiteral ? 3 : 4;
                memcpy(&value, src, channels);
                src += channels;
            }
            uint32_t pixel;
            memcpy(&pixel, row + i * 4, 4);
            const uint32_t sum = ((pixel & 0x7f7f7f7f) + (value & 0x7f7f7f7f)) ^ ((pixel ^ value) & 0x80808080u);
            memcpy(row + i * 4, &sum, 4);
        }
        row += 128;
        width -= 32;
    }
    memcpy(row, src, width * 4);
}

static int replay_packed(const struct PngRowIndex* index, const struct PngRestart* point, unsigned first,
                         unsigned rows, unsigned x, unsigned width, uint8_t* output,
                         int (*cancelled)(void*), void* context) {
    const unsigned source = index->stride / 4;
    const unsigned tiles = (source + tileWidth - 1) / tileWidth;
    const unsigned left = x / tileWidth * tileWidth;
    const unsigned right = (x + width + tileWidth - 1) / tileWidth * tileWidth;
    const unsigned span = (source < right ? source : right) - left;
    const uint32_t* offsets = (const uint32_t*)point->data + left / tileWidth;
    uint8_t* row = malloc(span * 4);
    if (!row) return 0;
    const unsigned start = first % pngRestartRows;
    for (unsigned i = 0; i < start + rows; ++i) {
        if (cancelled(context)) { free(row); return 0; }
        const uint8_t* src = point->data + offsets[i * tiles];
        if (i) decode_deltas(index->small_rgb, src, row, span);
        else memcpy(row, src, span * 4);
        if (i >= start) {
            memcpy(output, row + (x - left) * 4, width * 4);
            output += width * 4;
        }
    }
    free(row);
    return 1;
}

int ippview_next_png_scanline(struct PngScanlines* reader, uint8_t* output) {
    const unsigned y = reader->row;
    if (y >= reader->height) return 0;
    const unsigned in_band = y % inflateBandRows;
    const unsigned slot = y / inflateBandRows % 2;
    if (!in_band) {
        const HANDLE available[] = {reader->ready_slots[slot], reader->thread};
        if (WaitForMultipleObjects(2, available, FALSE, INFINITE) != WAIT_OBJECT_0) return 0;
    }
    uint8_t* raw = reader->bands[slot] + (size_t)in_band * reader->stride;
    const uint8_t* prior = in_band ? raw + 1 - reader->stride : reader->previous;
    const unsigned bytes = reader->stride - 1;
    if (reader->index && y % pngRestartRows == 0)
        memcpy(reader->index->prior + (size_t)(y / pngRestartRows) * bytes, prior, bytes);
    if (!unfilter(raw + 1, prior, bytes, raw[0], reader->channels)) return 0;
    if (reader->packed) pack_scanline(reader, raw + 1, prior);
    copy_rgba(output, raw + 1, bytes / reader->channels, reader->channels);
    if (in_band + 1 == inflateBandRows || y + 1 == reader->height) {
        memcpy(reader->previous, raw + 1, bytes);
        SetEvent(reader->free_slots[slot]);
    }
    ++reader->row;
    if (reader->index) reader->index->rows = reader->row;
    return 1;
}

int ippview_replay_png_rows(const struct PngRowIndex* index, unsigned first, unsigned rows,
                            unsigned x, unsigned width, uint8_t* output, int (*cancelled)(void*), void* context) {
    if (!ippview_png_index_complete(index) || !rows || first >= index->height || rows > index->height - first ||
        rows > pngRestartRows - first % pngRestartRows || !width || x >= index->stride / index->channels ||
        width > index->stride / index->channels - x) return 0;
    const unsigned block = first / pngRestartRows;
    struct PngRestart* point = &index->restarts[block];
    if (point->packed) return replay_packed(index, point, first, rows, x, width, output, cancelled, context);
    z_stream stream = {0};
    if (inflateCopy(&stream, &point->stream) != Z_OK) return 0;
    stream.next_in = point->data;
    stream.avail_in = point->size;
    const unsigned stride = index->stride;
    const uint8_t* prior = index->prior + (size_t)block * (stride - 1);
    enum { batch = 8 };
    uint8_t* buffer = malloc((size_t)(batch + 1) * stride);
    int ok = 0;
    if (!buffer) goto cleanup;
    // Inflate full rows but only undo prediction as far as the right edge.
    const unsigned end = first + rows;
    const unsigned right = (x + width) * index->channels;
    for (unsigned y = block * pngRestartRows; y < end;) {
        if (cancelled(context)) goto cleanup;
        const unsigned count = end - y < batch ? end - y : batch;
        stream.next_out = buffer;
        stream.avail_out = count * stride;
        const int status = inflate(&stream, Z_NO_FLUSH);
        if ((status != Z_OK && status != Z_STREAM_END) || stream.avail_out) goto cleanup;
        for (unsigned i = 0; i < count; ++i, ++y) {
            uint8_t* row = buffer + i * stride + 1;
            if (!unfilter(row, prior, right, row[-1], index->channels)) goto cleanup;
            if (y >= first) {
                copy_rgba(output, row + x * index->channels, width, index->channels);
                output += width * 4;
            }
            prior = row;
        }
        if (y < end) {
            memcpy(buffer + batch * stride, prior, right);
            prior = buffer + batch * stride;
        }
    }
    ok = 1;
cleanup:
    free(buffer);
    inflateEnd(&stream);
    return ok;
}
