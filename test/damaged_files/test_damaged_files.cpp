/*
 * Copyright (C) 2026, Glookast LLC
 * All Rights Reserved.
 *
 * Unit tests for reading damaged MXF files (GKX-1664)
 *
 * A damaged file must be refused with an error, or read without what is damaged. It must not end the process, hang it,
 * be read past the end of a buffer or make the library allocate memory for a count or length that the file states and
 * doesn't have. The tests write a clip, or a part of one, and damage it on purpose.
 *
 * Usage: test_damaged_files [<test name>]
 * Some of the tests end or hang the process if a check is missing; the name selects one test.
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#define __STDC_LIMIT_MACROS
#define __STDC_FORMAT_MACROS

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <string>
#include <vector>

#include <bmx/BMXException.h>
#include <bmx/ByteArray.h>
#include <bmx/EssenceType.h>
#include <bmx/Logging.h>
#include <bmx/Utils.h>
#include <bmx/avid_mxf/AvidClip.h>
#include <bmx/essence_parser/SoundConversion.h>
#include <bmx/mxf_op1a/OP1AFile.h>
#include <bmx/mxf_reader/FrameMetadataReader.h>
#include <bmx/mxf_reader/IndexTableHelper.h>
#include <bmx/mxf_reader/MXFFileReader.h>
#include <bmx/wave/WaveFileIO.h>
#include <bmx/wave/WaveReader.h>

#include <libMXF++/MXF.h>

#include <mxf/mxf_avid.h>
#include <mxf/mxf_index_table.h>
#include <mxf/mxf_labels_and_keys.h>
#include <mxf/mxf_memory_file.h>

using namespace std;
using namespace bmx;
using namespace mxfpp;


static int test_count = 0;
static int pass_count = 0;

#define CHECK(cond, ...) \
    do { if (!(cond)) { printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); return false; } } while(0)


// The largest block of memory allocated by C++ code; the libraries use the same operator new on Linux and macOS

static size_t g_largest_new = 0;

static void* counted_malloc(size_t size)
{
    if (size > g_largest_new)
        g_largest_new = size;
    return malloc(size > 0 ? size : 1);
}

static void* counted_new(size_t size)
{
    void *result = counted_malloc(size);
    if (!result)
        throw std::bad_alloc();
    return result;
}

#if !defined(_WIN32)
void* operator new(size_t size)               { return counted_new(size); }
void* operator new[](size_t size)             { return counted_new(size); }
// std::stable_sort uses these. The address sanitizer has its own, and reports memory from those that is freed here
void* operator new(size_t size, const std::nothrow_t&) noexcept   { return counted_malloc(size); }
void* operator new[](size_t size, const std::nothrow_t&) noexcept { return counted_malloc(size); }
void operator delete(void *p, const std::nothrow_t&) noexcept     { free(p); }
void operator delete[](void *p, const std::nothrow_t&) noexcept   { free(p); }
void operator delete(void *p) noexcept        { free(p); }
void operator delete[](void *p) noexcept      { free(p); }
void operator delete(void *p, size_t) noexcept   { free(p); }
void operator delete[](void *p, size_t) noexcept { free(p); }
#endif

static const size_t MB = 1024 * 1024;


static const mxfRational FRAME_RATE = {25, 1};
static const uint32_t FRAMES = 5;
static const uint32_t SOUND_SAMPLES = 1920;


typedef vector<unsigned char> Bytes;

static void push8(Bytes *d, uint8_t v)   { d->push_back(v); }
static void push16(Bytes *d, uint16_t v) { push8(d, (uint8_t)(v >> 8)); push8(d, (uint8_t)v); }
static void push32(Bytes *d, uint32_t v) { push16(d, (uint16_t)(v >> 16)); push16(d, (uint16_t)v); }
static void push_item(Bytes *d, uint16_t tag, const Bytes &value)
{
    push16(d, tag);
    push16(d, (uint16_t)value.size());
    d->insert(d->end(), value.begin(), value.end());
}

static void put(Bytes *d, size_t pos, uint64_t v, int size)
{
    for (int i = 0; i < size; i++)
        (*d)[pos + i] = (unsigned char)(v >> (8 * (size - 1 - i)));
}

static uint64_t get(const Bytes &d, size_t pos, int size)
{
    uint64_t v = 0;
    for (int i = 0; i < size; i++)
        v = (v << 8) | d[pos + i];
    return v;
}

static bool read_file(const string &filename, Bytes *d)
{
    FILE *f = fopen(filename.c_str(), "rb");
    CHECK(f, "failed to open %s", filename.c_str());
    fseek(f, 0, SEEK_END);
    d->resize((size_t)ftell(f));
    fseek(f, 0, SEEK_SET);
    size_t n = fread(&(*d)[0], 1, d->size(), f);
    fclose(f);
    CHECK(n == d->size(), "failed to read %s", filename.c_str());
    return true;
}

static bool write_file(const string &filename, const Bytes &d)
{
    FILE *f = fopen(filename.c_str(), "wb");
    CHECK(f, "failed to create %s", filename.c_str());
    size_t n = fwrite(&d[0], 1, d.size(), f);
    fclose(f);
    CHECK(n == d.size(), "failed to write %s", filename.c_str());
    return true;
}

struct KLV
{
    size_t key;
    size_t value;
    size_t len;
};

// The KLVs of a complete file
static vector<KLV> get_klvs(const Bytes &d)
{
    vector<KLV> klvs;
    size_t pos = 0;
    while (pos + 17 <= d.size()) {
        KLV klv;
        klv.key = pos;
        int llen = (d[pos + 16] & 0x80) ? (d[pos + 16] & 0x7f) : 0;
        klv.len = (size_t)(llen ? get(d, pos + 17, llen) : d[pos + 16]);
        klv.value = pos + 17 + llen;
        klvs.push_back(klv);
        pos = klv.value + klv.len;
    }
    return klvs;
}

static bool have_key(const Bytes &d, const KLV &klv, const mxfKey *key)
{
    // ignoring the registry version byte
    const unsigned char *k = (const unsigned char*)key;
    return memcmp(&d[klv.key], k, 7) == 0 && memcmp(&d[klv.key + 8], k + 8, 8) == 0;
}

// A reader for bytes in memory
class MemFile
{
public:
    MemFile(const Bytes &d) : bytes(d), mem(0), file(0)
    {
        if (!mxf_mem_file_open_read(&bytes[0], (int64_t)bytes.size(), 0, &mem))
            throw false;
        file = new File(mxf_mem_file_get_file(mem));
    }
    ~MemFile() { delete file; }

    Bytes bytes;
    MXFMemoryFile *mem;
    File *file;
};

typedef void (*edit_metadata)(OP1AFile *clip);

// the file source package UID of the next clips, if it is not null
static mxfUMID g_file_package_uid = g_Null_UMID;

// A clip of 2 sound tracks, which have a multiple descriptor, and optionally a picture track
static bool write_clip(const string &filename, bool picture, edit_metadata edit, int64_t partition_interval = 0)
{
    OP1AFile clip(OP1A_DEFAULT_FLAVOUR, File::openNew(filename), FRAME_RATE);
    if (partition_interval > 0)
        clip.SetPartitionInterval(partition_interval);
    if (!mxf_equals_umid(&g_file_package_uid, &g_Null_UMID))
        clip.SetFileSourcePackageUID(g_file_package_uid);

    OP1ATrack *picture_track = picture ? clip.CreateTrack(UNC_SD) : 0;
    OP1ATrack *sound_tracks[2];
    for (int i = 0; i < 2; i++)
        sound_tracks[i] = clip.CreateTrack(WAVE_PCM);

    clip.PrepareHeaderMetadata();
    if (edit)
        edit(&clip);
    clip.PrepareWrite();

    Bytes picture_frame(picture ? picture_track->GetSampleSize() : 1, 0x80);
    Bytes sound(SOUND_SAMPLES * 2);
    for (uint32_t frame = 0; frame < FRAMES; frame++) {
        if (picture)
            picture_track->WriteSamples(&picture_frame[0], (uint32_t)picture_frame.size(), 1);
        for (int i = 0; i < 2; i++) {
            memset(&sound[0], (int)(16 * i + frame + 1), sound.size());
            sound_tracks[i]->WriteSamples(&sound[0], (uint32_t)sound.size(), SOUND_SAMPLES);
        }
    }

    clip.CompleteWrite();
    return true;
}

// Reads the sound of a clip and compares it with what was written
static bool check_clip(const string &filename, MXFFileReader *reader)
{
    CHECK(reader->Open(filename) == MXFFileReader::MXF_RESULT_SUCCESS, "clip is refused");
    CHECK(reader->GetNumTrackReaders() == 2, "clip has %d tracks", (int)reader->GetNumTrackReaders());
    CHECK(reader->GetDuration() == FRAMES, "clip has duration %d", (int)reader->GetDuration());
    for (uint32_t frame = 0; frame < FRAMES; frame++) {
        CHECK(reader->Read(1) == 1, "failed to read frame %u", frame);
        for (int i = 0; i < 2; i++) {
            unique_ptr<Frame> f(reader->GetTrackReader(i)->GetFrameBuffer()->GetLastFrame(true));
            CHECK(f.get() && f->GetSize() == SOUND_SAMPLES * 2, "track %d frame %u has the wrong size", i, frame);
            CHECK(f->GetBytes()[0] == 16 * i + frame + 1, "track %d frame %u has the wrong content", i, frame);
        }
    }
    return true;
}


// ---- items and arrays

static const mxfKey ARRAY_KEY = MXF_ITEM_K(MultipleDescriptor, SubDescriptorUIDs);

// A metadata set with one item that is set to the bytes given
class ItemSet
{
public:
    ItemSet(const mxfKey *set_key) : header(&data_model), set(0)
    {
        if (!mxf_create_set(header.getCHeaderMetadata(), set_key, &set))
            throw false;
    }
    bool Set(const mxfKey *item_key, const Bytes &value)
    {
        return mxf_set_item(set, item_key, &value[0], (uint16_t)value.size()) != 0;
    }

    DataModel data_model;
    HeaderMetadata header;
    MXFMetadataSet *set;
};

class TestMetadataSet : public MetadataSet
{
public:
    TestMetadataSet(ItemSet *s) : MetadataSet(&s->header, s->set) {}
};

static Bytes make_array(uint32_t count, uint32_t element_len, size_t element_bytes)
{
    Bytes d;
    push32(&d, count);
    push32(&d, element_len);
    for (size_t i = 0; i < element_bytes; i++)
        push8(&d, (uint8_t)(i + 1));
    return d;
}

static bool test_array_count()
{
    ItemSet s(&MXF_SET_K(MultipleDescriptor));
    uint32_t count, element_len;
    uint8_t *element;
    MXFArrayItemIterator iter;

    // a correct array, and one with bytes after the elements
    for (int extra = 0; extra < 2; extra++) {
        CHECK(s.Set(&ARRAY_KEY, make_array(2, 16, 32 + 5 * extra)), "set failed");
        CHECK(mxf_get_array_item_count(s.set, &ARRAY_KEY, &count) && count == 2, "correct array has count %u", count);
        CHECK(mxf_get_array_item_element(s.set, &ARRAY_KEY, 1, &element) && element[0] == 17, "wrong element");
        CHECK(!mxf_get_array_item_element(s.set, &ARRAY_KEY, 2, &element), "got an element after the last one");
    }

    // an empty array, with any element length
    CHECK(s.Set(&ARRAY_KEY, make_array(0, 0, 0)), "set failed");
    CHECK(mxf_get_array_item_count(s.set, &ARRAY_KEY, &count) && count == 0, "empty array is refused");

    // the count is larger than the item; count * length is also more than 32 bits
    static const uint32_t counts[] = {3, 0x10000002, 0xffffffff};
    for (size_t i = 0; i < 3; i++) {
        CHECK(s.Set(&ARRAY_KEY, make_array(counts[i], 16, 32 + 15)), "set failed");
        CHECK(mxf_get_array_item_count(s.set, &ARRAY_KEY, &count) && count == 2, "count %u is returned", count);
        CHECK(mxf_get_array_item_element(s.set, &ARRAY_KEY, 1, &element) && element[0] == 17, "wrong element");
        CHECK(!mxf_get_array_item_element(s.set, &ARRAY_KEY, 2, &element), "got an element behind the item");

        CHECK(mxf_initialise_array_item_iterator(s.set, &ARRAY_KEY, &iter), "no iterator");
        uint32_t steps = 0;
        while (steps < 10 && mxf_next_array_item_element(&iter, &element, &element_len))
            steps++;
        CHECK(steps == 2, "iterator returned %u elements", steps);
    }

    // nothing is there but the count, and the array is read as an empty array
    CHECK(s.Set(&ARRAY_KEY, make_array(255, 16, 0)), "set failed");
    CHECK(mxf_get_array_item_count(s.set, &ARRAY_KEY, &count) && count == 0, "array header only has count %u", count);
    CHECK(!mxf_get_array_item_element(s.set, &ARRAY_KEY, 0, &element), "got an element behind the array header");
    CHECK(mxf_initialise_array_item_iterator(s.set, &ARRAY_KEY, &iter), "no iterator for the array header only");
    CHECK(!mxf_next_array_item_element(&iter, &element, &element_len), "iterator returned an element");
    CHECK(s.Set(&ARRAY_KEY, make_array(4, 0, 0)), "set failed");
    CHECK(!mxf_get_array_item_count(s.set, &ARRAY_KEY, &count), "element length 0 is accepted without data");

    // there is data, but not one element of the stated length
    CHECK(s.Set(&ARRAY_KEY, make_array(1, 16, 15)), "set failed");
    CHECK(!mxf_get_array_item_count(s.set, &ARRAY_KEY, &count), "array without an element is accepted");
    iter.numElements = 1;
    iter.currentElement = 0;
    CHECK(!mxf_initialise_array_item_iterator(s.set, &ARRAY_KEY, &iter), "iterator for no element");
    CHECK(!mxf_next_array_item_element(&iter, &element, &element_len), "the refused iterator returns an element");

    // the array header is cut
    CHECK(s.Set(&ARRAY_KEY, Bytes(4)), "set failed");
    iter.numElements = 1;
    iter.currentElement = 0;
    CHECK(!mxf_initialise_array_item_iterator(s.set, &ARRAY_KEY, &iter), "iterator for half an array header");
    CHECK(!mxf_next_array_item_element(&iter, &element, &element_len), "the refused iterator returns an element");
    CHECK(s.Set(&ARRAY_KEY, make_array(4, 0, 32)), "set failed");
    CHECK(!mxf_get_array_item_count(s.set, &ARRAY_KEY, &count), "element length 0 is accepted");
    return true;
}

// The typed array functions of libMXF++ read what is there
static bool test_typed_array()
{
    ItemSet s(&MXF_SET_K(RGBAEssenceDescriptor));
    const mxfKey *key = &MXF_ITEM_K(GenericPictureEssenceDescriptor, VideoLineMap);
    CHECK(s.Set(key, make_array(0x40000001, 4, 8)), "set failed");
    TestMetadataSet set(&s);
    g_largest_new = 0;
    vector<int32_t> v = set.getInt32ArrayItem(key);
    CHECK(v.size() == 2 && v[0] == 0x01020304 && v[1] == 0x05060708, "%d elements", (int)v.size());
    CHECK(g_largest_new < MB, "allocated %u bytes", (unsigned int)g_largest_new);

    // a wrong element length is refused as before
    CHECK(s.Set(key, make_array(2, 3, 8)), "set failed");
    bool refused = false;
    try { set.getInt32ArrayItem(key); }
    catch (const MXFException&) { refused = true; }
    CHECK(refused, "wrong element length is accepted");
    return true;
}

// A string without a terminator that has the maximum item size
static bool test_long_string()
{
    Bytes d(65535, 'a');
    CHECK(mxf_get_utf8string_size(&d[0], 65535) == 65535, "utf8 size %u", mxf_get_utf8string_size(&d[0], 65535));
    CHECK(mxf_get_iso7string_size(&d[0], 65535) == 65535, "iso7 size %u", mxf_get_iso7string_size(&d[0], 65535));
    vector<char> s(65536, 'x');
    mxf_get_utf8string(&d[0], 65535, &s[0]);
    CHECK(strlen(&s[0]) == 65534 && s[65535] == 'x', "utf8 string has length %d", (int)strlen(&s[0]));
    s.assign(65536, 'x');
    mxf_get_iso7string(&d[0], 65535, &s[0]);
    CHECK(strlen(&s[0]) == 65534 && s[65535] == 'x', "iso7 string has length %d", (int)strlen(&s[0]));

    CHECK(mxf_get_utf8string_size(&d[0], 65534) == 65535, "utf8 size of a 65534 character string");
    CHECK(mxf_get_iso7string_size(&d[0], 10) == 11, "iso7 size of a 10 character string");
    return true;
}

static bool test_j2k_ext_capabilities()
{
    Bytes d(3, 0); // a memory checker sees a 4th byte that is read
    mxfJ2KExtendedCapabilities result;
    CHECK(!mxf_get_j2k_ext_capabilities(&d[0], 3, &result), "capabilities of 3 bytes are accepted");
    d.resize(4, 0);
    CHECK(mxf_get_j2k_ext_capabilities(&d[0], 4, &result), "capabilities of 4 bytes are refused");
    return true;
}

// A JPEG 2000 picture of 240x135 with 3 components, which holds no more than the picture's sizes
static Bytes make_codestream(uint32_t tile_width, uint32_t tile_height)
{
    const uint32_t sizes[8] = {240, 135, 0, 0, tile_width, tile_height, 0, 0};
    Bytes d;
    push16(&d, 0xff4f);
    push16(&d, 0xff51);
    push16(&d, 38 + 3 * 3);
    push16(&d, 0);
    for (int i = 0; i < 8; i++)
        push32(&d, sizes[i]);
    push16(&d, 3);
    for (int i = 0; i < 3; i++) {
        push8(&d, 7);
        push8(&d, 1);
        push8(&d, 1);
    }
    push16(&d, 0xffd9);
    return d;
}

// The writer divides by the tile size that the picture states; a tile size of 0 ended the process on x86-64
static bool test_j2k_tile_size()
{
    static const struct
    {
        uint32_t tile_width;
        uint32_t tile_height;
        uint32_t stored_width; // 0: the picture is refused
        uint32_t stored_height;
    } tests[] =
    {
        {240, 135,  240,    135},
        {100, 100,  300,    200},
        {0,   135,  0,      0},
        {240, 0,    0,      0},
    };

    const string filename = "test_damaged_tile_size.mxf";
    for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
        Bytes picture = make_codestream(tests[i].tile_width, tests[i].tile_height);
        bool refused = false;
        try {
            OP1AFile clip(OP1A_DEFAULT_FLAVOUR, File::openNew(filename), FRAME_RATE);
            OP1ATrack *track = clip.CreateTrack(JPEG2000_RGBA);
            clip.PrepareWrite();
            track->WriteSamples(&picture[0], (uint32_t)picture.size(), 1);
            clip.CompleteWrite();
        } catch (const BMXException&) {
            refused = true;
        }
        CHECK(refused == (tests[i].stored_width == 0), "picture %d is %s", (int)i, refused ? "refused" : "accepted");
        if (!refused) {
            MXFFileReader reader;
            CHECK(reader.Open(filename) == MXFFileReader::MXF_RESULT_SUCCESS, "clip %d is refused", (int)i);
            const MXFPictureTrackInfo *info =
                dynamic_cast<const MXFPictureTrackInfo*>(reader.GetTrackReader(0)->GetTrackInfo());
            CHECK(info && info->stored_width == tests[i].stored_width && info->stored_height == tests[i].stored_height,
                  "clip %d has the wrong stored size", (int)i);
        }
    }
    remove(filename.c_str());
    return true;
}

// A Wave file with 40 bytes of samples
static Bytes make_wave(uint16_t channels, uint16_t bits, uint16_t block_size)
{
    static const char header[] = "RIFF\x4c\0\0\0WAVEfmt \x10\0\0\0\1\0\0\0\x80\xbb\0\0\0\0\0\0\0\0\0\0data\x28\0\0\0";
    Bytes d(header, header + 44);
    const uint16_t values[3] = {channels, block_size, bits};
    const size_t positions[3] = {22, 32, 34};
    for (int i = 0; i < 3; i++) {
        d[positions[i]] = (unsigned char)values[i];
        d[positions[i] + 1] = (unsigned char)(values[i] >> 8);
    }
    d.resize(d.size() + 40);
    return d;
}

// The block size was divided by the number of channels before that was checked; 0 channels ended the process on x86-64
static bool test_wave_format()
{
    static const struct
    {
        uint16_t channels;
        uint16_t bits;
        uint16_t block_size;
        int64_t duration; // 0: the file is refused
    } tests[] =
    {
        {2, 16, 4, 10},
        {1, 24, 3, 13},
        {1, 8,  1, 40},
        {0, 16, 4, 0},
        {0, 16, 0, 0},
        {2, 0,  0, 0},
        {2, 16, 0, 0},
        {0, 0,  0, 0},
    };

    const string filename = "test_damaged_wave.wav";
    for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
        if (!write_file(filename, make_wave(tests[i].channels, tests[i].bits, tests[i].block_size)))
            return false;
        unique_ptr<WaveReader> reader(WaveReader::Open(WaveFileIO::OpenRead(filename), true));
        CHECK((reader.get() == 0) == (tests[i].duration == 0), "file %d is %s", (int)i, reader.get() ? "opened" : "refused");
        if (reader.get()) {
            CHECK(reader->GetNumTracks() == tests[i].channels && reader->GetDuration() == tests[i].duration &&
                      reader->Read(5) == 5,
                  "file %d is not read right", (int)i);
        }
    }
    remove(filename.c_str());

    // the same for sound in an MXF file, which is split into its channels with the sizes that the file states
    const unsigned char samples[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    unsigned char channel[8] = {0};
    deinterleave_audio(samples, 8, 16, 2, 1, channel, 8);
    CHECK(channel[0] == 3 && channel[1] == 4 && channel[2] == 7 && channel[3] == 8, "wrong samples");
    for (int i = 0; i < 2; i++) {
        bool refused = false;
        try {
            deinterleave_audio(samples, 8, i == 0 ? 0 : 16, i == 0 ? 2 : 0, 0, channel, 8);
        } catch (const BMXException&) {
            refused = true;
        }
        CHECK(refused, "samples of size 0 are accepted, %d", i);
    }
    return true;
}

// The error for an item that is not there named the item with a line number that was used as a pointer
static bool test_missing_item()
{
    ItemSet s(&MXF_SET_K(MultipleDescriptor));
    TestMetadataSet set(&s);
    string message;
    try { set.getRawBytesItem(&ARRAY_KEY); }
    catch (const MXFException &ex) { message = ex.getMessage(); }
    CHECK(message.find("06 0e 2b 34") != string::npos || message.find("060e2b34") != string::npos,
          "message is '%s'", message.c_str());
    return true;
}

// An instance UID item of 8 bytes, followed by an item of 4 bytes, in a set that has a correct length
static bool test_short_instance_uid()
{
    const string filename = "test_damaged_short_uid.mxf";
    Bytes d;
    CHECK(write_clip(filename, false, 0) && read_file(filename, &d), "failed to write");
    MXFFileReader undamaged;
    if (!check_clip(filename, &undamaged))
        return false;

    int damaged = 0;
    vector<KLV> klvs = get_klvs(d);
    for (size_t i = 0; i < klvs.size(); i++) {
        if (!have_key(d, klvs[i], &MXF_SET_K(Identification)))
            continue;
        size_t pos = klvs[i].value;
        while (pos + 4 <= klvs[i].value + klvs[i].len) {
            if (get(d, pos, 2) == 0x3c0a && get(d, pos + 2, 2) == 16) {
                put(&d, pos + 2, 8, 2);
                put(&d, pos + 12, 0x3c0a0004, 4);
                damaged++;
                break;
            }
            pos += 4 + (size_t)get(d, pos + 2, 2);
        }
    }
    CHECK(damaged > 0, "no set was damaged");
    CHECK(write_file(filename, d), "failed to write");

    MXFFileReader reader;
    CHECK(reader.Open(filename) != MXFFileReader::MXF_RESULT_SUCCESS, "a set with half an instance UID is accepted");
    remove(filename.c_str());
    return true;
}


// ---- index table segments

struct EntryCount
{
    uint32_t delta;
    uint32_t index;
};

static int count_delta_entry(void *data, uint32_t, MXFIndexTableSegment*, int8_t, uint8_t, uint32_t)
{
    return ++((EntryCount*)data)->delta < 1000;
}

static int count_index_entry(void *data, uint32_t, MXFIndexTableSegment*, int8_t, int8_t, uint8_t, uint64_t, uint32_t*,
                             mxfRational*)
{
    return ++((EntryCount*)data)->index < 1000;
}

static bool read_segment(const Bytes &segment, bool avid, EntryCount *count)
{
    Bytes d = segment;
    size_t len = d.size();
    d.resize(len + 65536, 0); // what follows can be read as entries
    MemFile f(d);
    MXFIndexTableSegment *result = 0;
    memset(count, 0, sizeof(*count));
    int ok;
    if (avid)
        ok = mxf_avid_read_index_table_segment_2(f.file->getCFile(), len, count_delta_entry, count, count_index_entry,
                                                 count, &result);
    else
        ok = mxf_read_index_table_segment_2(f.file->getCFile(), len, count_delta_entry, count, count_index_entry,
                                            count, &result);
    if (ok)
        mxf_free_index_table_segment(&result);
    return ok != 0;
}

static Bytes make_index_entries(uint32_t count, uint32_t entry_len, uint32_t num_held)
{
    Bytes d;
    push32(&d, count);
    push32(&d, entry_len);
    d.resize(8 + (size_t)num_held * entry_len, 0);
    return d;
}

static bool test_index_entry_count()
{
    EntryCount count;
    for (int avid = 0; avid < 2; avid++) {
        const char *name = avid ? "avid" : "standard";
        Bytes d;
        push_item(&d, 0x3f0a, make_index_entries(3, 11, 3));
        CHECK(read_segment(d, avid != 0, &count) && count.index == 3, "%s: correct entries are refused", name);

        // the size of the entries is 11 in 32 bits
        d.clear();
        push_item(&d, 0x3f0a, make_index_entries(0xba2e8ba4, 11, 1));
        put(&d, 2, 8 + (uint32_t)(0xba2e8ba4u * 11u), 2);
        CHECK(!read_segment(d, avid != 0, &count), "%s: 0xba2e8ba4 entries are accepted", name);
        CHECK(count.index == 0, "%s: %u entries were read for a false count", name, count.index);

        // more entries than there is segment
        d.clear();
        push_item(&d, 0x3f0a, make_index_entries(500, 11, 2));
        CHECK(!read_segment(d, avid != 0, &count), "%s: 500 entries are accepted", name);
        CHECK(count.index == 0, "%s: %u entries were read for a false count", name, count.index);

        // an entry that is shorter than what is read for it
        d.clear();
        push_item(&d, 0x3f0a, make_index_entries(2, 4, 2));
        CHECK(!read_segment(d, avid != 0, &count), "%s: entry length 4 is accepted", name);
        CHECK(count.index == 0, "%s: %u entries of length 4 were read", name, count.index);

        // delta entries; 0x2aaaaaab * 6 is 2 in 32 bits
        d.clear();
        push_item(&d, 0x3f09, make_index_entries(2, 6, 2));
        CHECK(read_segment(d, avid != 0, &count) && count.delta == 2, "%s: correct delta entries are refused", name);
        d.clear();
        Bytes delta = make_index_entries(0x2aaaaaab, 6, 0);
        delta.resize(8 + 2);
        push_item(&d, 0x3f09, delta);
        CHECK(!read_segment(d, avid != 0, &count), "%s: 0x2aaaaaab delta entries are accepted", name);
        CHECK(count.delta == 0, "%s: %u delta entries were read for a false count", name, count.delta);
    }
    return true;
}

// Memory is allocated for entries that are there and not for the number the file states
static bool test_append_index_entries()
{
    static const uint32_t ENTRIES = 200000;
    // 11 bytes for each of 0x1745d175 entries is 7 bytes in 32 bits
    static const uint32_t stated[] = {ENTRIES, 0x1745d175, 0xffffffff};
    for (int i = 0; i < 3; i++) {
        IndexTableHelperSegment segment;
        segment.setIndexStartPosition(0);
        segment.setIndexDuration(ENTRIES);
        g_largest_new = 0;
        segment.AppendIndexEntry(stated[i], 1, -1, 0x80, 0);
        CHECK(g_largest_new < 4 * MB, "allocated %.0f bytes for 1 of %u entries", (double)g_largest_new, stated[i]);
        for (uint32_t e = 1; e < ENTRIES; e++)
            segment.AppendIndexEntry(stated[i], (int8_t)(e % 100), (int8_t)-(int)(e % 50), (uint8_t)e, (int64_t)e * 1000);
        CHECK(g_largest_new < 8 * MB, "allocated %.0f bytes for %u entries", (double)g_largest_new, ENTRIES);
        for (uint32_t e = 1; e < ENTRIES; e++) {
            int8_t temporal_offset, key_frame_offset;
            uint8_t flags;
            int64_t offset;
            CHECK(segment.GetEditUnit(e, &temporal_offset, &key_frame_offset, &flags, &offset) == 0 &&
                      temporal_offset == (int8_t)(e % 100) && key_frame_offset == (int8_t)-(int)(e % 50) &&
                      flags == (uint8_t)e && offset == (int64_t)e * 1000,
                  "entry %u is not what was appended", e);
        }
        CHECK(segment.CanAppendIndexEntry() == (stated[i] > ENTRIES), "the number of entries is not kept");

        IndexTableHelperSegment copy;
        copy.CopyIndexEntries(&segment, ENTRIES);
        CHECK(!copy.CanAppendIndexEntry(), "an entry can be appended to a complete copy");

        // a copy can be copied, and a copy of entries that are not there is refused
        IndexTableHelperSegment copy_2;
        copy_2.setIndexStartPosition(0);
        copy_2.setIndexDuration(1000);
        copy_2.CopyIndexEntries(&copy, 1000);
        int8_t temporal_offset, key_frame_offset;
        uint8_t flags;
        int64_t offset;
        CHECK(copy_2.GetEditUnit(999, &temporal_offset, &key_frame_offset, &flags, &offset) == 0 && offset == 999000,
              "entry 999 of a copy is not what was appended");
        IndexTableHelperSegment copy_3;
        bool refused = false;
        try { copy_3.CopyIndexEntries(&copy_2, 1001); }
        catch (const BMXException&) { refused = true; }
        CHECK(refused, "1001 of 1000 entries are copied");
    }
    return true;
}


// ---- references

static const int LEVELS = 30;

static GenericDescriptor* get_file_descriptor(OP1AFile *clip)
{
    vector<SourcePackage*> packages = clip->GetHeaderMetadata()->getPreface()->findFileSourcePackages();
    return packages[0]->getDescriptor();
}

static void add_descriptor_to_itself(OP1AFile *clip)
{
    MultipleDescriptor *desc = dynamic_cast<MultipleDescriptor*>(get_file_descriptor(clip));
    desc->appendSubDescriptorUIDs(desc);
}

static MultipleDescriptor* create_multiple_descriptor(OP1AFile *clip)
{
    MultipleDescriptor *desc = new MultipleDescriptor(clip->GetHeaderMetadata());
    desc->setSampleRate(FRAME_RATE);
    desc->setEssenceContainer(MXF_EC_L(MultipleWrappings));
    return desc;
}

// each level names the next level twice, and the last level names a sound descriptor or the first level
static void add_levels(OP1AFile *clip, bool circle)
{
    MultipleDescriptor *top = dynamic_cast<MultipleDescriptor*>(get_file_descriptor(clip));
    MultipleDescriptor *last = top;
    GenericDescriptor *sound = top->getSubDescriptorUIDs()[0];
    for (int i = 0; i < LEVELS; i++) {
        MultipleDescriptor *next = create_multiple_descriptor(clip);
        last->appendSubDescriptorUIDs(next);
        if (!circle)
            last->appendSubDescriptorUIDs(next);
        last = next;
    }
    last->appendSubDescriptorUIDs(circle ? top : sound);
}

static void add_levels_named_twice(OP1AFile *clip) { add_levels(clip, false); }
static void add_levels_in_circle(OP1AFile *clip)   { add_levels(clip, true); }

static bool test_descriptor_circle()
{
    const string filename = "test_damaged_descriptor_circle.mxf";
    CHECK(write_clip(filename, false, add_descriptor_to_itself), "failed to write");
    MXFFileReader reader;
    MXFFileReader::OpenResult result = reader.Open(filename);
    CHECK(result == MXFFileReader::MXF_RESULT_INVALID_FILE, "a descriptor in itself has result %d", (int)result);

    CHECK(write_clip(filename, false, add_levels_in_circle), "failed to write");
    MXFFileReader reader2;
    result = reader2.Open(filename);
    CHECK(result == MXFFileReader::MXF_RESULT_INVALID_FILE, "a circle of descriptors has result %d", (int)result);
    remove(filename.c_str());
    return true;
}

// a set that is referenced twice is not an error; 30 levels of it are 2^30 steps
static bool test_descriptor_named_twice()
{
    const string filename = "test_damaged_descriptor_twice.mxf";
    CHECK(write_clip(filename, false, add_levels_named_twice), "failed to write");
    MXFFileReader reader;
    if (!check_clip(filename, &reader))
        return false;
    remove(filename.c_str());
    return true;
}

// the source clip of a file source package that refers to its own track, one frame later
static void refer_to_itself(OP1AFile *clip)
{
    SourcePackage *package = clip->GetHeaderMetadata()->getPreface()->findFileSourcePackages()[0];
    vector<GenericTrack*> tracks = package->getTracks();
    for (size_t i = 0; i < tracks.size(); i++) {
        Track *track = dynamic_cast<Track*>(tracks[i]);
        Sequence *sequence = track ? dynamic_cast<Sequence*>(track->getSequence()) : 0;
        if (!sequence)
            continue;
        vector<StructuralComponent*> components = sequence->getStructuralComponents();
        for (size_t c = 0; c < components.size(); c++) {
            SourceClip *source_clip = dynamic_cast<SourceClip*>(components[c]);
            if (source_clip) {
                source_clip->setSourcePackageID(package->getPackageUID());
                source_clip->setSourceTrackID(track->getTrackID());
                source_clip->setStartPosition(1);
            }
        }
    }
}

static bool test_package_circle()
{
    const string filename = "test_damaged_package_circle.mxf";
    CHECK(write_clip(filename, false, refer_to_itself), "failed to write");
    MXFFileReader reader;
    if (!check_clip(filename, &reader))
        return false;
    CHECK(!reader.HavePhysicalSourceTimecode(), "a physical source package was found");
    remove(filename.c_str());
    return true;
}

// The list of components of one track after the other is cut to the array header, which still states a component. The
// clip is refused, or read with all its tracks; it was opened without the track that lost its components.
static bool test_lost_components()
{
    static const unsigned char list[12] = {0x10, 0x01, 0, 24, 0, 0, 0, 1, 0, 0, 0, 16}; // 1 reference of 16 bytes

    const string filename = "test_damaged_lost_components.mxf";
    CHECK(write_clip(filename, false, 0), "failed to write");
    Bytes intact;
    if (!read_file(filename, &intact))
        return false;

    int num_refused = 0;
    int num_read = 0;
    for (size_t pos = 0; pos + 28 <= intact.size(); pos++) {
        if (memcmp(&intact[pos], list, sizeof(list)) != 0)
            continue;
        Bytes d = intact;
        put(&d, pos + 2, 8, 2);
        put(&d, pos + 12, 0xfff0, 2); // the rest is an unknown item
        put(&d, pos + 14, 12, 2);
        if (!write_file(filename, d))
            return false;
        MXFFileReader reader;
        if (reader.Open(filename) != MXFFileReader::MXF_RESULT_SUCCESS) {
            num_refused++;
            continue;
        }
        CHECK(reader.GetNumTrackReaders() == 2, "opened with %d of 2 tracks", (int)reader.GetNumTrackReaders());
        num_read++;
    }
    CHECK(num_refused >= 2 && num_read >= 1, "%d clips are refused and %d are read", num_refused, num_read);
    remove(filename.c_str());
    return true;
}

// An OP-Atom file also lists the tracks that are in other files, and is read if one of those lost its components. It is
// refused if its own track did.
static bool test_lost_components_op_atom()
{
    static const unsigned char list[12] = {0x10, 0x01, 0, 24, 0, 0, 0, 1, 0, 0, 0, 16}; // 1 reference of 16 bytes

    const string filenames[2] = {"test_damaged_lost_components_a1.mxf", "test_damaged_lost_components_a2.mxf"};
    {
        AvidClip clip(AVID_DEFAULT_FLAVOUR, FRAME_RATE, new DefaultMXFFileFactory(), true);
        for (int i = 0; i < 2; i++)
            clip.CreateTrack(WAVE_PCM, filenames[i]);
        clip.PrepareWrite();
        Bytes sound(SOUND_SAMPLES * 2, 1);
        for (uint32_t i = 0; i < FRAMES * 2; i++)
            clip.WriteSamples(i % 2, &sound[0], (uint32_t)sound.size(), SOUND_SAMPLES);
        clip.CompleteWrite();
    }
    Bytes intact;
    if (!read_file(filenames[0], &intact))
        return false;

    vector<mxfUUID> sequences; // of the sound tracks: the one in this file and the one in the other file
    {
        MXFFileReader reader;
        CHECK(reader.Open(filenames[0]) == MXFFileReader::MXF_RESULT_SUCCESS, "the intact clip is refused");
        vector<GenericTrack*> tracks = reader.GetHeaderMetadata()->getPreface()->findMaterialPackage()->getTracks();
        for (size_t i = 0; i < tracks.size(); i++) {
            StructuralComponent *sequence = dynamic_cast<Track*>(tracks[i])->getSequence();
            mxfUL data_def = sequence->getDataDefinition();
            if (mxf_get_ddef_enum(&data_def) == MXF_SOUND_DDEF)
                sequences.push_back(sequence->getInstanceUID());
        }
    }
    CHECK(sequences.size() == 2, "clip has %d sound tracks", (int)sequences.size());

    for (int i = 0; i < 2; i++) {
        Bytes d = intact;
        int num_damaged = 0;
        for (size_t pos = 0; pos + 16 <= d.size(); pos++) {
            if (memcmp(&d[pos], &sequences[i], 16) != 0 || get(d, pos - 4, 4) != 0x3c0a0010)
                continue;
            for (size_t j = pos + 16; j < pos + 128 && j + 28 <= d.size(); j++) {
                if (memcmp(&d[j], list, sizeof(list)) == 0) {
                    put(&d, j + 2, 8, 2);
                    put(&d, j + 12, 0xfff0, 2); // the rest is an unknown item
                    put(&d, j + 14, 12, 2);
                    num_damaged++;
                    break;
                }
            }
        }
        CHECK(num_damaged > 0, "sequence %d is not found", i);
        if (!write_file(filenames[0], d))
            return false;

        MXFFileReader reader;
        bool opened = (reader.Open(filenames[0]) == MXFFileReader::MXF_RESULT_SUCCESS);
        CHECK(opened == (i == 1), "the file is %s with track %d damaged", opened ? "read" : "refused", i);
        CHECK(!opened || (reader.GetNumTrackReaders() == 1 && reader.GetDuration() == FRAMES * SOUND_SAMPLES),
              "the file is not read right");
    }
    remove(filenames[0].c_str());
    remove(filenames[1].c_str());
    return true;
}

// A tape source package with a timecode that starts at 0. The clip is g_tape_position frames into the tape. With
// g_copy_position >= 0 the clip is a copy of another file, which is g_copy_position into the tape and has no edit rate.
static const mxfRational TAPE_RATE = {50, 1};
static const mxfRational ZERO_RATE = {0, 1};
static int64_t g_tape_position = 0;
static mxfRational g_tape_rate = TAPE_RATE;
static int64_t g_copy_position = -1;

static void add_tape_track(OP1AFile *clip, SourcePackage *tape, uint32_t id, mxfRational rate, const mxfUL &data_def,
                           StructuralComponent *component)
{
    Track *track = new Track(clip->GetHeaderMetadata());
    tape->appendTracks(track);
    track->setTrackID(id);
    track->setTrackNumber(id);
    track->setEditRate(rate);
    track->setOrigin(0);
    Sequence *sequence = new Sequence(clip->GetHeaderMetadata());
    track->setSequence(sequence);
    sequence->setDataDefinition(data_def);
    sequence->setDuration(1000000);
    sequence->appendStructuralComponents(component);
    component->setDataDefinition(data_def);
    component->setDuration(1000000);
}

static SourceClip* create_source_clip(OP1AFile *clip, mxfUMID package_uid, uint32_t track_id, int64_t position)
{
    SourceClip *source_clip = new SourceClip(clip->GetHeaderMetadata());
    source_clip->setSourcePackageID(package_uid);
    source_clip->setSourceTrackID(track_id);
    source_clip->setStartPosition(position);
    return source_clip;
}

static SourcePackage* add_source_package(OP1AFile *clip, GenericDescriptor *descriptor)
{
    Preface *preface = clip->GetHeaderMetadata()->getPreface();
    SourcePackage *file_package = preface->findFileSourcePackages()[0];
    SourcePackage *package = new SourcePackage(clip->GetHeaderMetadata());
    preface->getContentStorage()->appendPackages(package);
    package->setPackageUID(OP1AFile::CreatePackageUID());
    package->setPackageCreationDate(file_package->getPackageCreationDate());
    package->setPackageModifiedDate(file_package->getPackageModifiedDate());
    package->setDescriptor(descriptor);
    return package;
}

static void add_tape(OP1AFile *clip)
{
    HeaderMetadata *header = clip->GetHeaderMetadata();
    SourcePackage *file_package = header->getPreface()->findFileSourcePackages()[0];

    SourcePackage *tape = add_source_package(
        clip, dynamic_cast<GenericDescriptor*>(header->createAndWrap(&MXF_SET_K(TapeDescriptor))));
    add_tape_track(clip, tape, 1, g_tape_rate, MXF_DDEF_L(Sound), create_source_clip(clip, g_Null_UMID, 0, 0));
    TimecodeComponent *timecode = new TimecodeComponent(header);
    timecode->setRoundedTimecodeBase(25);
    timecode->setDropFrame(false);
    timecode->setStartTimecode(0);
    add_tape_track(clip, tape, 2, FRAME_RATE, MXF_DDEF_L(Timecode), timecode);

    mxfUMID source_uid = tape->getPackageUID();
    if (g_copy_position >= 0) {
        SourcePackage *copied = add_source_package(clip, create_multiple_descriptor(clip));
        add_tape_track(clip, copied, 1, ZERO_RATE, MXF_DDEF_L(Sound),
                       create_source_clip(clip, source_uid, 1, g_copy_position));
        source_uid = copied->getPackageUID();
    }

    vector<GenericTrack*> tracks = file_package->getTracks();
    for (size_t i = 0; i < tracks.size(); i++) {
        Track *track = dynamic_cast<Track*>(tracks[i]);
        Sequence *sequence = track ? dynamic_cast<Sequence*>(track->getSequence()) : 0;
        SourceClip *source_clip = sequence ? dynamic_cast<SourceClip*>(sequence->getStructuralComponents()[0]) : 0;
        if (source_clip) {
            source_clip->setSourcePackageID(source_uid);
            source_clip->setSourceTrackID(1);
            source_clip->setStartPosition(g_tape_position);
        }
    }
}

// The clip is read without the source timecode if what leads to the timecode is damaged
static bool test_source_timecode()
{
    static const mxfRational no_rate = {1, 4095}; // less than one unit in a second
    static const struct
    {
        int64_t position;
        mxfRational rate;
        int64_t copy_position;
        int64_t timecode; // -1: there is none
    } tests[] =
    {
        {250,           TAPE_RATE,  -1,     250},
        {0,             TAPE_RATE,  -1,     0},
        {INT64_MIN,     TAPE_RATE,  -1,     -1},    // 1 bit of position 0; ended the process
        {250,           no_rate,    -1,     -1},
        {0,             no_rate,    -1,     0},
        {250,           ZERO_RATE,  -1,     -1},    // was timecode 0
        {0,             TAPE_RATE,  0,      0},
        {0,             TAPE_RATE,  7,      -1},
    };

    const string filename = "test_damaged_source_timecode.mxf";
    for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
        g_tape_position = tests[i].position;
        g_tape_rate = tests[i].rate;
        g_copy_position = tests[i].copy_position;
        CHECK(write_clip(filename, false, add_tape), "failed to write");
        MXFFileReader reader;
        if (!check_clip(filename, &reader))
            return false;
        CHECK(reader.HavePhysicalSourceTimecode() == (tests[i].timecode >= 0), "timecode %d is %s", (int)i,
              tests[i].timecode >= 0 ? "missing" : "there");
        if (tests[i].timecode >= 0) {
            int64_t offset = reader.GetPhysicalSourceTimecode(0).GetOffset();
            CHECK(offset == tests[i].timecode, "timecode %d is %" PRId64, (int)i, offset);
        }
    }
    remove(filename.c_str());
    return true;
}

// The essence is in other files
static vector<string> g_external_files;

static void make_external(OP1AFile *clip)
{
    ContentStorage *storage = clip->GetHeaderMetadata()->getPreface()->getContentStorage();
    storage->getEssenceContainerData()[0]->setBodySID(0);
    for (size_t i = 0; i < g_external_files.size(); i++) {
        NetworkLocator *locator = new NetworkLocator(clip->GetHeaderMetadata());
        locator->setURLString(g_external_files[i]);
        get_file_descriptor(clip)->appendLocators(locator);
    }
}

static int g_external_warnings = 0;

static void count_external_warnings(LogLevel level, const char*, const char *format, va_list)
{
    if (level == WARN_LOG && strstr(format, "external MXF file"))
        g_external_warnings++;
}

static bool write_external_clip(const string &filename, const string &external_1, const string &external_2)
{
    g_external_files.clear();
    g_external_files.push_back(external_1);
    if (!external_2.empty())
        g_external_files.push_back(external_2);
    return write_clip(filename, false, make_external);
}

static bool test_external_files()
{
    const string clip = "test_damaged_external_clip.mxf";
    const string file_1 = "test_damaged_external_1.mxf";
    const string file_2 = "test_damaged_external_2.mxf";

    // a clip that is named twice is opened once and read
    g_file_package_uid = OP1AFile::CreatePackageUID();
    bool written = write_clip(clip, false, 0) && write_external_clip(file_1, clip, clip);
    g_file_package_uid = g_Null_UMID;
    CHECK(written, "failed to write");
    {
        MXFFileReader reader;
        if (!check_clip(file_1, &reader))
            return false;
    }

    // 2 files that name each other. The first file opens the second for each of its 2 tracks, which skips the first
    // for each of its 2 tracks and is then refused because it has no essence: 2 * (2 + 1) warnings
    CHECK(write_external_clip(file_1, file_2, "") && write_external_clip(file_2, file_1, ""), "failed to write");
    g_external_warnings = 0;
    vlog2_func default_vlog2 = bmx::vlog2;
    bmx::vlog2 = count_external_warnings;
    MXFFileReader reader;
    MXFFileReader::OpenResult result = reader.Open(file_1);
    bmx::vlog2 = default_vlog2;
    CHECK(result == MXFFileReader::MXF_RESULT_NO_ESSENCE, "files without essence have result %d", (int)result);
    CHECK(g_external_warnings == 6, "%d warnings", g_external_warnings);

    remove(clip.c_str());
    remove(file_1.c_str());
    remove(file_2.c_str());
    return true;
}

// Partition packs that state each other as the previous partition, in a file without a random index pack
static bool test_partition_circle()
{
    const string filename = "test_damaged_partition_circle.mxf";
    Bytes d;
    CHECK(write_clip(filename, true, 0, 1) && read_file(filename, &d), "failed to write");

    vector<KLV> klvs = get_klvs(d);
    vector<KLV> partitions;
    for (size_t i = 0; i < klvs.size(); i++) {
        mxfKey key;
        memcpy(&key, &d[klvs[i].key], 16);
        if (mxf_is_partition_pack(&key))
            partitions.push_back(klvs[i]);
    }
    CHECK(partitions.size() >= 4, "%d partitions", (int)partitions.size());
    CHECK(d[klvs.back().key + 13] == 0x11, "no random index pack");
    d.resize(klvs.back().key);
    CHECK(write_file(filename, d), "failed to write");
    {
        unique_ptr<File> file(File::openRead(filename));
        CHECK(file->readPartitions() && file->getPartitions().size() == partitions.size(),
              "partitions of a file without a random index pack are not read");
    }

    // ThisPartition is at offset 8 and PreviousPartition at offset 16
    // the footer refers to partition 2, 2 refers to 1 and 1 refers to 2; 1 states a position after 2
    uint64_t pos_1 = partitions[1].key, pos_2 = partitions[2].key;
    put(&d, partitions.back().value + 16, pos_2, 8);
    put(&d, partitions[2].value + 16, pos_1, 8);
    put(&d, partitions[1].value + 8, pos_2 + 1, 8);
    put(&d, partitions[1].value + 16, pos_2, 8);
    CHECK(write_file(filename, d), "failed to write");
    {
        unique_ptr<File> file(File::openRead(filename));
        CHECK(!file->readPartitions(), "partitions that refer to each other are accepted");
    }
    remove(filename.c_str());
    return true;
}


// ---- lengths

static bool test_skip()
{
    MemFile f(Bytes(1000, 0));
    f.file->seek(500, SEEK_SET);
    CHECK(!mxf_skip(f.file->getCFile(), (uint64_t)0 - 20), "a length of 2^64 - 20 is skipped");
    CHECK(f.file->tell() == 500, "file position is %d", (int)f.file->tell());
    CHECK(mxf_skip(f.file->getCFile(), 20) && f.file->tell() == 520, "20 bytes are not skipped");
    return true;
}

static bool test_byte_array()
{
    bmx::ByteArray a;
    a.Grow(100);
    a.SetSize(100);
    bool refused = false;
    try { a.Grow(UINT32_MAX - 50); }
    catch (const BMXException&) { refused = true; }
    CHECK(refused, "a size of 2^32 + 49 is accepted with %u bytes allocated", a.GetAllocatedSize());
    a.Grow(200);
    CHECK(a.GetAllocatedSize() >= 300, "%u bytes allocated for 300", a.GetAllocatedSize());
    return true;
}

static bool test_zero_rate()
{
    bool refused = false;
    try { convert_position(ZERO_RATIONAL, 10, FRAME_RATE, ROUND_AUTO); }
    catch (const BMXException&) { refused = true; }
    CHECK(refused, "a position is converted from rate 0/0");
    CHECK(convert_position(FRAME_RATE, 10, SAMPLING_RATE_48K, ROUND_AUTO) == 19200, "wrong position");
    CHECK(convert_position(FRAME_RATE, -10, SAMPLING_RATE_48K, ROUND_AUTO) == -19200, "wrong negative position");

    // -2^63 is its own negative and was converted without end
    refused = false;
    try { convert_position(FRAME_RATE, INT64_MIN, SAMPLING_RATE_48K, ROUND_AUTO); }
    catch (const BMXException&) { refused = true; }
    CHECK(refused, "position -2^63 is converted");
    CHECK(convert_position(FRAME_RATE, INT64_MIN, FRAME_RATE, ROUND_AUTO) == INT64_MIN, "wrong position, same rate");

    // the sampling rate and the frame rate are read from the file; the division ended the process on x86-64
    mxfRational damaged_rate = {48000, 0};
    vector<uint32_t> sequence;
    CHECK(!get_sample_sequence(FRAME_RATE, damaged_rate, &sequence) && sequence.empty(), "sequence for 48000/0");
    damaged_rate.numerator = 0;
    damaged_rate.denominator = 1;
    CHECK(!get_sample_sequence(damaged_rate, SAMPLING_RATE_48K, &sequence) && sequence.empty(), "sequence for 0/1");
    CHECK(get_sample_sequence(FRAME_RATE, SAMPLING_RATE_48K, &sequence) && sequence.size() == 1 && sequence[0] == 1920,
          "wrong sequence for 25/1 and 48000/1");

    CHECK(get_rounded_tc_base(FRAME_RATE) == 25, "wrong timecode base");
    mxfRational tc_rate = {30000, 1001};
    CHECK(get_rounded_tc_base(tc_rate) == 30, "wrong timecode base for 30000/1001");
    tc_rate.denominator = 0;
    CHECK(get_rounded_tc_base(tc_rate) == 0, "wrong timecode base for 30000/0");
    tc_rate.numerator = INT32_MAX; // 2^29 when rounded
    tc_rate.denominator = 4;
    CHECK(get_rounded_tc_base(tc_rate) == 0, "wrong timecode base for a large rate");

    // -2^63 / -1 ends the process on x86-64
    static const mxfRational negative_rate = {-1, 1 << 30};
    static const mxfRational lowest_rate = {INT32_MIN, 1};
    convert_position(negative_rate, 4, lowest_rate, ROUND_DOWN);
    CHECK(convert_position(negative_rate, 1, lowest_rate, ROUND_DOWN) == (int64_t)1 << 61, "wrong position, rates below 0");

    // less than one unit in 2 seconds: 1 bit of 25/1. A division by 0 ended the process on x86-64
    static const mxfRational slow_rate = {25, 65537};
    CHECK(get_duration_string(100, slow_rate) == "00:00:00:00", "wrong duration string for 25/65537");
    CHECK(get_generic_duration_string_2(100, slow_rate) == "00:00:00:00", "wrong 2nd duration string for 25/65537");
    CHECK(get_duration_string(100, FRAME_RATE) == "00:00:04:00", "wrong duration string");
    CHECK(get_generic_duration_string_2(100, FRAME_RATE) == "00:00:04:00 @25Hz", "wrong 2nd duration string");

    // -2^31 has no positive value in 32 bits; the division by -1 that followed ends the process on x86
    for (int32_t i = 1; i <= 100; i++) {
        Rational rate = {INT32_MIN, i};
        Rational reduced = reduce_rational(rate);
        CHECK(reduced.denominator > 0 && reduced.numerator < 0 &&
              (int64_t)reduced.numerator * i == (int64_t)INT32_MIN * reduced.denominator,
              "-2^31/%d is reduced to %d/%d", i, reduced.numerator, reduced.denominator);
    }
    for (int32_t i = 1; i <= 100; i++) {
        Rational rate = {i, INT32_MIN};
        Rational reduced = reduce_rational(rate);
        if (i % 2) // the denominator stays 2^31, which is not an int32_t
            CHECK(reduced == ZERO_RATIONAL, "%d/-2^31 is reduced to %d/%d", i, reduced.numerator, reduced.denominator);
        else
            CHECK(reduced.denominator > 0 && (int64_t)reduced.numerator * INT32_MIN == (int64_t)i * reduced.denominator,
                  "%d/-2^31 is reduced to %d/%d", i, reduced.numerator, reduced.denominator);
    }
    Rational rate = {INT32_MIN, -1};
    CHECK(reduce_rational(rate) == ZERO_RATIONAL, "2^31/1 is not refused");
    rate.numerator = -50;
    rate.denominator = -2;
    CHECK(reduce_rational(rate) == FRAME_RATE, "-50/-2 is not 25/1");
    return true;
}

// A picture element that states 3 GB, in a file without an index table
static bool test_element_length()
{
    const string filename = "test_damaged_element_length.mxf";
    Bytes d;
    CHECK(write_clip(filename, true, 0) && read_file(filename, &d), "failed to write");
    vector<KLV> klvs = get_klvs(d);
    int elements = 0;
    for (size_t i = 0; i < klvs.size(); i++) {
        mxfKey key;
        memcpy(&key, &d[klvs[i].key], 16);
        if (mxf_is_index_table_segment(&key)) {
            d[klvs[i].key + 15] = 0x7f; // an unknown KLV
        } else if (mxf_is_gc_essence_element(&key) && key.octet12 == 0x15) {
            CHECK(d[klvs[i].key + 16] == 0x87 || d[klvs[i].key + 16] == 0x83, "length size 0x%02x", d[klvs[i].key + 16]);
            if (d[klvs[i].key + 16] == 0x87) {
                put(&d, klvs[i].key + 17, 0xc0000000, 7);
                elements++;
            }
        }
    }
    if (elements == 0) {
        // a 4 byte length can't be stated, so the first element's length is written over its first bytes
        for (size_t i = 0; i < klvs.size() && elements == 0; i++) {
            mxfKey key;
            memcpy(&key, &d[klvs[i].key], 16);
            if (mxf_is_gc_essence_element(&key) && key.octet12 == 0x15) {
                d[klvs[i].key + 16] = 0x84;
                put(&d, klvs[i].key + 17, 0xc0000000, 4);
                elements++;
            }
        }
    }
    CHECK(elements > 0, "no element was damaged");
    CHECK(write_file(filename, d), "failed to write");

    g_largest_new = 0;
    MXFFileReader reader;
    CHECK(reader.Open(filename) == MXFFileReader::MXF_RESULT_SUCCESS, "clip is refused");
    CHECK(reader.Read(1) != 1 && reader.ReadError(), "an element of 3 GB is read");
    CHECK(reader.ReadErrorMessage().find("exceeds the file size") != string::npos, "error message is '%s'",
          reader.ReadErrorMessage().c_str());
    CHECK(g_largest_new < 64 * MB, "allocated %.0f bytes", (double)g_largest_new);
    remove(filename.c_str());
    return true;
}

// Reads the header metadata from memory and returns the file position after it
static bool read_header(const Bytes &d, const KLV &primer, uint64_t header_byte_count, int64_t *end)
{
    MemFile f(d);
    DataModel data_model;
    HeaderMetadata header(&data_model);
    mxfKey key;
    memcpy(&key, &d[primer.key], 16);
    f.file->seek((int64_t)primer.value, SEEK_SET);
    bool result = mxf_read_header_metadata(f.file->getCFile(), header.getCHeaderMetadata(), header_byte_count, &key,
                                           (uint8_t)(primer.value - primer.key - 16), primer.len) != 0;
    *end = f.file->tell();
    return result;
}

// A primer pack that states 2^32 - 1 entries, and a set that states 16 MB, in front of 8 MB of zeros, eg. silence.
// The zeros must not be read as header metadata: a primer entry of 18 bytes takes about 50 bytes of memory
static bool test_header_lengths()
{
    const string filename = "test_damaged_header_lengths.mxf";
    Bytes d;
    CHECK(write_clip(filename, false, 0) && read_file(filename, &d), "failed to write");
    vector<KLV> klvs = get_klvs(d);
    size_t p = 0;
    while (p < klvs.size() && !mxf_is_primer_pack((const mxfKey*)&d[klvs[p].key]))
        p++;
    CHECK(p > 0 && p + 1 < klvs.size(), "no primer pack");
    uint64_t header_byte_count = get(d, klvs[0].value + 32, 8);
    int64_t header_end = (int64_t)(klvs[p].key + header_byte_count);
    d.resize((size_t)header_end);
    d.resize((size_t)header_end + 8 * MB, 0);

    int64_t end;
    CHECK(read_header(d, klvs[p], header_byte_count, &end) && end == header_end, "header metadata is refused");

    Bytes damaged = d;
    put(&damaged, klvs[p].value, UINT32_MAX, 4);
    CHECK(!read_header(damaged, klvs[p], header_byte_count, &end), "a primer pack of 2^32 - 1 entries is accepted");
    CHECK(end <= header_end, "primer pack is read up to %d, the header ends at %d", (int)end, (int)header_end);

    const KLV &set = klvs[p + 1];
    CHECK(d[set.key + 16] == 0x83, "length size 0x%02x", d[set.key + 16]);
    damaged = d;
    put(&damaged, set.key + 17, 0xffffff, 3);
    CHECK(!read_header(damaged, klvs[p], header_byte_count, &end), "a set of 16 MB is accepted");
    CHECK(end <= header_end, "set is read up to %d, the header ends at %d", (int)end, (int)header_end);

    remove(filename.c_str());
    return true;
}

static int64_t g_stated_size = 0;
static int64_t stated_size(MXFFileSysData*) { return g_stated_size; }
static int not_seekable(MXFFileSysData*)    { return 0; }

// A correct picture element of 33 MB in a file that isn't seekable, that has no known size, and that ends with it
static bool test_large_element()
{
    const string filename = "test_damaged_large_element.mxf";
    const uint32_t size = 33 * MB;
    Bytes d;
    CHECK(write_clip(filename, true, 0) && read_file(filename, &d), "failed to write");
    remove(filename.c_str());
    vector<KLV> klvs = get_klvs(d);
    for (size_t k = 0; k < klvs.size(); k++) {
        if (mxf_is_index_table_segment((const mxfKey*)&d[klvs[k].key]))
            d[klvs[k].key + 15] = 0x7f; // an unknown KLV, because the index is for the smaller element
    }
    size_t i = 0;
    while (i < klvs.size() && !(mxf_is_gc_essence_element((const mxfKey*)&d[klvs[i].key]) && d[klvs[i].key + 12] == 0x15))
        i++;
    CHECK(i < klvs.size(), "no picture element");
    Bytes large(d.begin(), d.begin() + klvs[i].key + 16);
    push8(&large, 0x87);
    push8(&large, 0);
    push16(&large, 0);
    push32(&large, size);
    large.resize(large.size() + size, 0x42);
    int64_t element_end = (int64_t)large.size();
    large.insert(large.end(), d.begin() + klvs[i].value + klvs[i].len, d.end());

    static const char *names[] = {"not seekable", "without a size", "ends with the element", "ends before it"};
    for (int c = 0; c < 4; c++) {
        MXFMemoryFile *mem;
        CHECK(mxf_mem_file_open_read(&large[0], (int64_t)large.size(), 0, &mem), "failed to open memory");
        MXFFile *c_file = mxf_mem_file_get_file(mem);
        c_file->size = stated_size;
        g_stated_size = (c < 2 ? 0 : element_end - (c == 3 ? 1 : 0));
        if (c == 0)
            c_file->is_seekable = not_seekable;
        MXFFileReader reader;
        CHECK(reader.Open(new File(c_file), filename) == MXFFileReader::MXF_RESULT_SUCCESS, "file %s is refused", names[c]);
        uint32_t num_read = reader.Read(1);
        if (c == 3) {
            CHECK(num_read == 0 && reader.ReadErrorMessage().find("exceeds the file size") != string::npos,
                  "file that %s: message is '%s'", names[c], reader.ReadErrorMessage().c_str());
            continue;
        }
        CHECK(num_read == 1, "file %s: element is refused: %s", names[c], reader.ReadErrorMessage().c_str());
        bool found = false;
        for (size_t t = 0; t < reader.GetNumTrackReaders(); t++) {
            unique_ptr<Frame> f(reader.GetTrackReader(t)->GetFrameBuffer()->GetLastFrame(true));
            found = found || (f.get() && f->GetSize() == size && f->GetBytes()[size - 1] == 0x42);
        }
        CHECK(found, "file %s: no frame of 33 MB", names[c]);
    }
    return true;
}

static bool test_system_item_array()
{
    static const mxfKey key = MXF_SS1_ELEMENT_KEY(0x01, 0x00);
    for (int i = 0; i < 2; i++) {
        uint32_t stated = (i == 0 ? 2 : 0x20000002); // 8 * 0x20000002 is 16 in 32 bits
        Bytes d;
        push16(&d, 0x0102);
        push16(&d, 8 + 16);
        push32(&d, stated);
        push32(&d, 8);
        size_t len = d.size() + 16;
        d.resize(4 * MB, 0);
        MemFile f(d);
        SystemScheme1Reader reader(f.file, FRAME_RATE, false);
        g_largest_new = 0;
        bool refused = false;
        try { CHECK(reader.ProcessFrameMetadata(&key, len), "not a system scheme 1 element"); }
        catch (const BMXException&) { refused = true; }
        CHECK(refused == (i == 1), "%u timecodes are %s", stated, refused ? "refused" : "accepted");
        CHECK(g_largest_new < MB, "allocated %u bytes for %u timecodes", (unsigned int)g_largest_new, stated);
    }
    return true;
}


struct Test
{
    const char *name;
    bool (*run)();
};

static const Test TESTS[] =
{
    {"array_count",             test_array_count},
    {"typed_array",             test_typed_array},
    {"long_string",             test_long_string},
    {"j2k_ext_capabilities",    test_j2k_ext_capabilities},
    {"j2k_tile_size",           test_j2k_tile_size},
    {"wave_format",             test_wave_format},
    {"missing_item",            test_missing_item},
    {"short_instance_uid",      test_short_instance_uid},
    {"index_entry_count",       test_index_entry_count},
    {"append_index_entries",    test_append_index_entries},
    {"descriptor_circle",       test_descriptor_circle},
    {"descriptor_named_twice",  test_descriptor_named_twice},
    {"package_circle",          test_package_circle},
    {"lost_components",         test_lost_components},
    {"lost_components_op_atom", test_lost_components_op_atom},
    {"source_timecode",         test_source_timecode},
    {"external_files",          test_external_files},
    {"partition_circle",        test_partition_circle},
    {"skip",                    test_skip},
    {"byte_array",              test_byte_array},
    {"zero_rate",               test_zero_rate},
    {"element_length",          test_element_length},
    {"large_element",           test_large_element},
    {"header_lengths",          test_header_lengths},
    {"system_item_array",       test_system_item_array},
};

int main(int argc, const char **argv)
{
    printf("Damaged file tests\n");
    for (size_t i = 0; i < sizeof(TESTS) / sizeof(TESTS[0]); i++) {
        if (argc > 1 && strcmp(argv[1], TESTS[i].name) != 0)
            continue;
        test_count++;
        printf("  TEST: %s ... ", TESTS[i].name);
        fflush(stdout);
        bool passed = false;
        try {
            passed = TESTS[i].run();
        } catch (const BMXException &ex) {
            printf("FAIL: BMX exception: %s\n", ex.what());
        } catch (const MXFException &ex) {
            printf("FAIL: MXF exception: %s\n", ex.getMessage().c_str());
        } catch (...) {
            printf("FAIL: unknown exception\n");
        }
        if (passed) {
            pass_count++;
            printf("PASS\n");
        }
        fflush(stdout);
    }
    printf("%d of %d tests passed\n", pass_count, test_count);
    return (test_count > 0 && pass_count == test_count) ? 0 : 1;
}
