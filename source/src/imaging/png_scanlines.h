#pragma once

#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

struct PngScanlines;
struct PngRowIndex;

enum { pngRestartRows = 192 };
struct PngIndexLayout {
    unsigned width, height, channels;
    uint64_t file_bytes;
    int deflate_only;
};
typedef struct PngRowIndex* (*PngBeginIndex)(void*, const struct PngIndexLayout*);
unsigned ippview_png_processors(void);
size_t ippview_png_index_bytes(const struct PngIndexLayout* layout);
struct PngRowIndex* ippview_create_png_index(const struct PngIndexLayout* layout);
void ippview_release_png_index(struct PngRowIndex* index);
int ippview_png_index_complete(const struct PngRowIndex* index);
int ippview_replay_png_rows(const struct PngRowIndex* index, unsigned first, unsigned rows,
                            unsigned x, unsigned width, uint8_t* output, int (*cancelled)(void*), void* context);

struct PngScanlines* ippview_start_png_scanlines(FILE* file, unsigned width, unsigned height, unsigned channels,
                                                int (*cancelled)(void*), void* context, PngBeginIndex begin_index);
int ippview_indexing_png(const struct PngScanlines* reader);
int ippview_next_png_scanline(struct PngScanlines* reader, uint8_t* output);
void ippview_close_png_scanlines(struct PngScanlines* reader);

#ifdef __cplusplus
}
#endif
