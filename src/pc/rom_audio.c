// Runtime reconstruction of the audio-bank metadata that the ROM-free build
// leaves as placeholders in gSoundDataADSR (see tools/gen_rom_free_audio.py and
// tools/assemble_sound.py --rom-manifest).
//
// The N64 ROM stores the original CTL (instrument) table in big-endian format.
// We parse it once, index every sample by its absolute ROM address, and then
// copy each sample's ADPCM codebook, loop and tuning into the matching field of
// the compiled (native-endian) CTL blob. The sample *data* itself, the TBL and
// the music sequences are already loaded from the ROM by rom_assets_load().
#include "rom_audio.h"
#include "rom_checker.h"
#include "sound_data.h"
#include "pc/debuglog.h"
#include <PR/ultratypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// US ROM locations of the audio tables (assets.json "@sound ctl us"/"@sound tbl us").
#define ROM_CTL_OFFSET 5748512u
#define ROM_CTL_SIZE   97856u
#define ROM_TBL_OFFSET 5846368u
#define ROM_TBL_HEADER_READ 8192u

#define KIND_BOOK   0
#define KIND_LOOP   1
#define KIND_TUNING 2

struct RomAudioPatch {
    u32 ctlOffset;   // byte offset into gSoundDataADSR
    u32 romAddr;     // absolute ROM address of the sample
    u8  kind;        // KIND_BOOK / KIND_LOOP / KIND_TUNING
};

static const struct RomAudioPatch sPatches[] = {
#include "sound/rom_audio_patches.inc.c"
};
#define PATCH_COUNT ((int)(sizeof(sPatches) / sizeof(sPatches[0])))

struct RomSampleInfo {
    u32 romAddr;
    u32 bookOff;   // offset of the book within the ROM ctl blob
    u32 loopOff;   // offset of the loop within the ROM ctl blob
    float tuning;
};

#define MAX_SAMPLES 8192
static struct RomSampleInfo sSamples[MAX_SAMPLES];
static int sNumSamples = 0;

// Big-endian readers over the ROM ctl blob.
static u32 rd32(const u8 *p) {
    return ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | (u32)p[3];
}
static u16 rd16(const u8 *p) {
    return (u16)(((u16)p[0] << 8) | (u16)p[1]);
}
// Native-endian writers into gSoundDataADSR (which is compiled native-endian).
static void wr32(u8 *p, u32 v) { memcpy(p, &v, 4); }
static void wr16(u8 *p, u16 v) { memcpy(p, &v, 2); }

static int sample_cmp(const void *a, const void *b) {
    u32 x = ((const struct RomSampleInfo *)a)->romAddr;
    u32 y = ((const struct RomSampleInfo *)b)->romAddr;
    return (x > y) - (x < y);
}

static void add_sample(u32 romAddr, u32 bookOff, u32 loopOff, float tuning) {
    if (sNumSamples >= MAX_SAMPLES) { return; }
    sSamples[sNumSamples].romAddr = romAddr;
    sSamples[sNumSamples].bookOff = bookOff;
    sSamples[sNumSamples].loopOff = loopOff;
    sSamples[sNumSamples].tuning = tuning;
    sNumSamples++;
}

// Record one AudioBankSound (sample pointer + tuning) from the ROM ctl.
static void parse_sound(const u8 *sound, const u8 *bankData, const u8 *blob, u32 tblBankRomBase) {
    u32 sampleAddr = rd32(sound + 0);
    if (sampleAddr == 0) { return; }
    const u8 *sample = bankData + sampleAddr;
    u32 sampleAddrInTbl = rd32(sample + 4);
    u32 loopPtr = rd32(sample + 8);
    u32 bookPtr = rd32(sample + 12);
    u32 romAddr = tblBankRomBase + sampleAddrInTbl;

    u32 tbits = rd32(sound + 4);
    float tuning;
    memcpy(&tuning, &tbits, 4);

    add_sample(romAddr, (u32)(bankData + bookPtr - blob), (u32)(bankData + loopPtr - blob), tuning);
}

static void parse_rom_ctl(const u8 *blob, const u8 *tblHeader) {
    u16 ctlCount = rd16(blob + 2);
    u16 tblCount = rd16(tblHeader + 2);
    u16 count = ctlCount < tblCount ? ctlCount : tblCount;

    for (u16 i = 0; i < count; i++) {
        u32 ctlOff = rd32(blob + 4 + i * 8);
        u32 tblEntryOff = rd32(tblHeader + 4 + i * 8);
        u32 tblBankRomBase = ROM_TBL_OFFSET + tblEntryOff;

        const u8 *bankStart = blob + ctlOff;
        u32 numInst = rd32(bankStart + 0);
        u32 numDrums = rd32(bankStart + 4);
        const u8 *bankData = bankStart + 16;

        // Instruments: pointer table right after the drum pointer.
        for (u32 j = 0; j < numInst; j++) {
            u32 instAddr = rd32(bankData + 4 + j * 4);
            if (instAddr == 0) { continue; }
            const u8 *inst = bankData + instAddr;
            parse_sound(inst + 8,  bankData, blob, tblBankRomBase); // sound_lo
            parse_sound(inst + 16, bankData, blob, tblBankRomBase); // sound_med
            parse_sound(inst + 24, bankData, blob, tblBankRomBase); // sound_hi
        }

        // Drums: pointer table at drumBase.
        u32 drumBase = rd32(bankData + 0);
        if (drumBase != 0 && numDrums > 0) {
            for (u32 j = 0; j < numDrums; j++) {
                u32 drumAddr = rd32(bankData + drumBase + j * 4);
                if (drumAddr == 0) { continue; }
                const u8 *drum = bankData + drumAddr;
                parse_sound(drum + 4, bankData, blob, tblBankRomBase);
            }
        }
    }
}

static void apply_patches(const u8 *blob) {
    int patched = 0, missed = 0;
    for (int i = 0; i < PATCH_COUNT; i++) {
        const struct RomAudioPatch *p = &sPatches[i];
        struct RomSampleInfo key = { .romAddr = p->romAddr };
        struct RomSampleInfo *info = bsearch(&key, sSamples, sNumSamples,
                                             sizeof(struct RomSampleInfo), sample_cmp);
        if (info == NULL) { missed++; continue; }
        u8 *dst = gSoundDataADSR + p->ctlOffset;

        if (p->kind == KIND_BOOK) {
            const u8 *book = blob + info->bookOff;
            s32 order = (s32)rd32(book + 0);
            s32 npred = (s32)rd32(book + 4);
            if (order != 2 || npred != 2) { missed++; continue; }
            wr32(dst + 0, (u32)order);
            wr32(dst + 4, (u32)npred);
            for (int k = 0; k < 8 * order * npred; k++) {
                wr16(dst + 8 + k * 2, rd16(book + 8 + k * 2));
            }
        } else if (p->kind == KIND_LOOP) {
            const u8 *loop = blob + info->loopOff;
            u32 start = rd32(loop + 0);
            u32 end   = rd32(loop + 4);
            s32 count = (s32)rd32(loop + 8);
            wr32(dst + 0, start);
            wr32(dst + 4, end);
            wr32(dst + 8, (u32)count);
            wr32(dst + 12, 0);
            if (count != 0) {
                for (int k = 0; k < 16; k++) {
                    wr16(dst + 16 + k * 2, rd16(loop + 16 + k * 2));
                }
            }
        } else { // KIND_TUNING
            memcpy(dst, &info->tuning, 4);
        }
        patched++;
    }
    LOG_INFO("rom_audio: patched %d fields (%d misses) from ROM", patched, missed);
}

void rom_audio_patch(void) {
    if (PATCH_COUNT == 0) { return; } // build already embedded real metadata

    FILE *f = fopen(gRomFilename, "rb");
    if (f == NULL) {
        LOG_ERROR("rom_audio: could not open ROM '%s'", gRomFilename);
        return;
    }

    u8 *blob = malloc(ROM_CTL_SIZE);
    u8 *tblHeader = malloc(ROM_TBL_HEADER_READ);
    if (blob == NULL || tblHeader == NULL) {
        LOG_ERROR("rom_audio: out of memory");
        free(blob); free(tblHeader); fclose(f);
        return;
    }

    fseek(f, ROM_CTL_OFFSET, SEEK_SET);
    size_t got = fread(blob, 1, ROM_CTL_SIZE, f);
    fseek(f, ROM_TBL_OFFSET, SEEK_SET);
    size_t gotTbl = fread(tblHeader, 1, ROM_TBL_HEADER_READ, f);
    fclose(f);

    if (got != ROM_CTL_SIZE || gotTbl < 16) {
        LOG_ERROR("rom_audio: short read on audio tables (ctl=%zu tbl=%zu)", got, gotTbl);
        free(blob); free(tblHeader);
        return;
    }

    sNumSamples = 0;
    parse_rom_ctl(blob, tblHeader);
    qsort(sSamples, sNumSamples, sizeof(struct RomSampleInfo), sample_cmp);
    apply_patches(blob);

    free(blob);
    free(tblHeader);
}
