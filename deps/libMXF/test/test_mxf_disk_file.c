/*
 * Copyright (C) 2026, Glookast LLC
 * All Rights Reserved.
 *
 *
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are met:
 *
 *     * Redistributions of source code must retain the above copyright notice,
 *       this list of conditions and the following disclaimer.
 *     * Redistributions in binary form must reproduce the above copyright
 *       notice, this list of conditions and the following disclaimer in the
 *       documentation and/or other materials provided with the distribution.
 *     * Neither the name of the British Broadcasting Corporation nor the names
 *       of its contributors may be used to endorse or promote products derived
 *       from this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER OR CONTRIBUTORS BE
 * LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#include <mxf/mxf.h>
#include <mxf/mxf_file.h>


#define DATA_SIZE   (1024 * 1024 + 17)
#define ENTRY_SIZE  11


#define CHECK(cmd) \
    if (!(cmd)) \
    { \
        fprintf(stderr, "'%s' failed in %s:%d\n", #cmd, __FILENAME__, __LINE__); \
        exit(1); \
    }


/* no two places of the file look alike for a long way */
static uint8_t byte_at(int64_t pos)
{
    return (uint8_t)((pos * 2654435761u) >> 13);
}

static void write_part(const char *filename, const char *mode, int64_t from, int64_t to, uint8_t change)
{
    int64_t i;
    FILE *file = fopen(filename, mode);
    CHECK(file);
    CHECK(fseek(file, (long)from, SEEK_SET) == 0);
    for (i = from; i < to; i++)
        CHECK(fputc(byte_at(i) ^ change, file) != EOF);
    CHECK(fclose(file) == 0);
}

#if defined(__linux__)
/* the read calls that this process has made, or -1 when the system doesn't say */
static long read_calls(void)
{
    char line[128];
    long calls = -1;
    FILE *io = fopen("/proc/self/io", "r");
    if (!io)
        return -1;
    while (fgets(line, sizeof(line), io)) {
        if (sscanf(line, "syscr: %ld", &calls) == 1)
            break;
    }
    fclose(io);
    return calls;
}
#endif

static void check_bytes(MXFFile *file, int64_t pos, uint32_t count, uint8_t change)
{
    uint8_t data[4096];
    uint32_t i;
    CHECK(count <= sizeof(data));
    CHECK(mxf_file_tell(file) == pos);
    CHECK(mxf_file_read(file, data, count) == count);
    for (i = 0; i < count; i++)
        CHECK(data[i] == (byte_at(pos + i) ^ change));
}


/* As the entries of an index table are read: 1, 1, 1 and 8 bytes. The size of the C library's own buffer is the file
   system's to say (4096 on most, 2 on an Avid NEXIS), so the reads are counted: 4096 would need 256 of them. */
static void test_small_reads(const char *filename)
{
    MXFFile *file;
    int64_t pos = 0;
#if defined(__linux__)
    long before, after;
#endif

    CHECK(mxf_disk_file_open_read(filename, &file));
#if defined(__linux__)
    before = read_calls();
#endif
    while (pos + ENTRY_SIZE <= DATA_SIZE) {
        check_bytes(file, pos, 1, 0);
        check_bytes(file, pos + 1, 1, 0);
        check_bytes(file, pos + 2, 1, 0);
        check_bytes(file, pos + 3, 8, 0);
        pos += ENTRY_SIZE;
    }
#if defined(__linux__)
    after = read_calls();
    if (before >= 0) {
        printf("%ld reads for %d bytes\n", after - before, DATA_SIZE);
        CHECK(after - before < 40);
    }
#endif
    mxf_file_close(&file);
}

static void test_seeks(const char *filename)
{
    static const int64_t places[] = {0, 1, 65535, 65536, 65537, 70000, 200000, 199999, 199000, 3, 1048400, 65536, 12, 0};
    MXFFile *file;
    size_t i;

    CHECK(mxf_disk_file_open_read(filename, &file));
    CHECK(mxf_file_size(file) == DATA_SIZE);
    for (i = 0; i < sizeof(places) / sizeof(places[0]); i++) {
        CHECK(mxf_file_seek(file, places[i], SEEK_SET));
        check_bytes(file, places[i], 25, 0);
        CHECK(mxf_file_seek(file, 100, SEEK_CUR));
        check_bytes(file, places[i] + 125, 25, 0);
        if (places[i] > 100) {
            CHECK(mxf_file_seek(file, -200, SEEK_CUR));
            check_bytes(file, places[i] - 50, 25, 0);
        }
    }
    CHECK(mxf_file_seek(file, -30, SEEK_END));
    check_bytes(file, DATA_SIZE - 30, 30, 0);
    CHECK(mxf_file_getc(file) == EOF);
    CHECK(mxf_file_eof(file));
    mxf_file_close(&file);
}

/* A file that another process still writes: its header is written anew, and it gets longer. */
static void test_growing_file(const char *filename)
{
    MXFFile *file;

    CHECK(mxf_disk_file_open_read(filename, &file));

    /* Not on Windows: a seek stays within the buffer there and nothing drops it, with this library's buffer or without. */
#if !defined(_WIN32)
    /* the first seek of a stream always reads anew (glibc), so it's not the one that is tested */
    CHECK(mxf_file_seek(file, 2000, SEEK_SET));
    check_bytes(file, 2000, 25, 0);
    CHECK(mxf_file_seek(file, 0, SEEK_SET));
    check_bytes(file, 0, 1000, 0);
    write_part(filename, "r+b", 0, 1000, 0xff);
    CHECK(mxf_file_seek(file, 0, SEEK_SET));
    check_bytes(file, 0, 1000, 0xff);
    write_part(filename, "r+b", 500, 1000, 0x0f);
    CHECK(mxf_file_seek(file, -500, SEEK_CUR));
    check_bytes(file, 500, 500, 0x0f);

    CHECK(mxf_file_seek(file, -10, SEEK_END));
    check_bytes(file, DATA_SIZE - 10, 10, 0);
    write_part(filename, "r+b", DATA_SIZE - 10, DATA_SIZE, 0xf0);
    CHECK(mxf_file_seek(file, -10, SEEK_END));
    check_bytes(file, DATA_SIZE - 10, 10, 0xf0);
#endif

    CHECK(mxf_file_seek(file, DATA_SIZE, SEEK_SET));
    CHECK(mxf_file_getc(file) == EOF);
    write_part(filename, "r+b", DATA_SIZE, DATA_SIZE + 3000, 0);
    CHECK(mxf_file_size(file) == DATA_SIZE + 3000);
    CHECK(mxf_file_seek(file, DATA_SIZE, SEEK_SET));
    check_bytes(file, DATA_SIZE, 3000, 0);
    mxf_file_close(&file);
}

static void usage(const char *cmd)
{
    fprintf(stderr, "Usage: %s filename\n", cmd);
}

int main(int argc, const char *argv[])
{
    if (argc != 2) {
        usage(argv[0]);
        return 1;
    }

    write_part(argv[1], "wb", 0, DATA_SIZE, 0);
    test_small_reads(argv[1]);
    test_seeks(argv[1]);
    test_growing_file(argv[1]);

    return 0;
}
