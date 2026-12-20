/* Host test for the PSRAM thumbnail cache: direct-mapped memory slots,
 * source size/mtime/generation keys, dimension checks and lazy pixel
 * allocation. Uses the real implementation with RAM SD-lock doubles and
 * temporary source files only (no cache files are written to disk). */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../../main/thumb_cache.c"

/* media_host stub maps heap_caps_* to these host doubles. */
#undef free
void *test_heap_malloc(size_t size, unsigned caps)
{
    (void)caps;
    return malloc(size);
}
void *test_heap_calloc(size_t count, size_t size, unsigned caps)
{
    (void)caps;
    return calloc(count, size);
}
void *test_heap_aligned_alloc(size_t alignment, size_t size, unsigned caps)
{
    (void)alignment; (void)caps;
    return malloc(size);
}
void test_heap_free(void *ptr) { free(ptr); }

/* ---------------- SD lock/mount doubles ---------------- */
static unsigned lock_calls;
static uint32_t generation = 1;
bool sd_card_io_lock(TickType_t timeout)
{
    (void)timeout;
    ++lock_calls;
    return true;
}
void sd_card_io_unlock(void) {}
bool sd_card_is_mounted(void) { return true; }
bool sd_card_is_present(void) { return true; }
uint32_t sd_card_get_generation(void) { return generation; }

/* ---------------- helpers ---------------- */
static uint8_t img_pixels[100 * 100 * 2];
static uint8_t home_pixels[148 * 148 * 2];
static uint8_t video_pixels[176 * 176 * 2];
static uint8_t out_pixels[176 * 176 * 2];

static const char *source1 = "thumbcache_test_source1.jpg";
static const char *source2 = "thumbcache_test_source2.jpg";

static void fill(uint8_t *pixels, size_t bytes, unsigned seed)
{
    for (size_t i = 0; i < bytes; ++i)
        pixels[i] = (uint8_t)(i * 17U + seed);
}

static void write_source(const char *path, unsigned bytes, unsigned seed)
{
    FILE *fp = fopen(path, "wb");
    assert(fp);
    for (unsigned i = 0; i < bytes; ++i) fputc((int)((i * 31U + seed) & 0xFFU), fp);
    assert(fclose(fp) == 0);
}

int main(void)
{
    fill(img_pixels, sizeof(img_pixels), 1);
    fill(home_pixels, sizeof(home_pixels), 2);
    fill(video_pixels, sizeof(video_pixels), 3);
    write_source(source1, 1000, 1);
    write_source(source2, 2000, 2);

    assert(!thumb_cache_load(THUMB_CACHE_IMG, source1, 100, 100, out_pixels));
    thumb_cache_store(THUMB_CACHE_IMG, source1, 100, 100, img_pixels);
    assert(thumb_cache_load(THUMB_CACHE_IMG, source1, 100, 100, out_pixels));
    assert(!memcmp(out_pixels, img_pixels, sizeof(img_pixels)));
    /* Dimension and kind checks. */
    assert(!thumb_cache_load(THUMB_CACHE_IMG, source1, 101, 100, out_pixels));
    assert(!thumb_cache_load(THUMB_CACHE_IMG, source1, 100, 99, out_pixels));
    assert(!thumb_cache_load(THUMB_CACHE_VIDEO, source1, 176, 176, out_pixels));
    assert(!thumb_cache_load(THUMB_CACHE_HOME, source1, 148, 148, out_pixels));

    /* Different buffers/sizes per kind. */
    thumb_cache_store(THUMB_CACHE_HOME, source1, 148, 148, home_pixels);
    thumb_cache_store(THUMB_CACHE_VIDEO, source1, 176, 176, video_pixels);
    assert(thumb_cache_load(THUMB_CACHE_HOME, source1, 148, 148, out_pixels));
    assert(!memcmp(out_pixels, home_pixels, sizeof(home_pixels)));
    assert(thumb_cache_load(THUMB_CACHE_VIDEO, source1, 176, 176, out_pixels));
    assert(!memcmp(out_pixels, video_pixels, sizeof(video_pixels)));

    /* A different source path is a miss until stored. */
    assert(!thumb_cache_load(THUMB_CACHE_IMG, source2, 100, 100, out_pixels));
    thumb_cache_store(THUMB_CACHE_IMG, source2, 100, 100, img_pixels);
    assert(thumb_cache_load(THUMB_CACHE_IMG, source2, 100, 100, out_pixels));

    /* Rewriting the source file changes size -> old entry misses. */
    write_source(source1, 1200, 9);
    memset(out_pixels, 0, sizeof(out_pixels));
    assert(!thumb_cache_load(THUMB_CACHE_IMG, source1, 100, 100, out_pixels));
    thumb_cache_store(THUMB_CACHE_IMG, source1, 100, 100, home_pixels);
    assert(thumb_cache_load(THUMB_CACHE_IMG, source1, 100, 100, out_pixels));
    assert(!memcmp(out_pixels, home_pixels, sizeof(img_pixels)));

    /* SD remount generation invalidates everything without freeing slots. */
    generation = 2;
    assert(!thumb_cache_load(THUMB_CACHE_IMG, source2, 100, 100, out_pixels));
    assert(!thumb_cache_load(THUMB_CACHE_VIDEO, source1, 176, 176, out_pixels));
    thumb_cache_store(THUMB_CACHE_VIDEO, source1, 176, 176, video_pixels);
    assert(thumb_cache_load(THUMB_CACHE_VIDEO, source1, 176, 176, out_pixels));
    assert(lock_calls >= 8);

    /* The real cache must not create any files in the working directory. */
    struct stat st;
    assert(stat("thumbcache_test_source1.jpg", &st) == 0);
    assert(stat("thumbcache_test_source2.jpg", &st) == 0);

    remove(source1);
    remove(source2);
    puts("PASS PSRAM thumbnail cache: source keys, dimensions, kinds, generation and no cache files");
    return 0;
}
