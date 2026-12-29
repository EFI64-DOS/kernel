#include "iso9660.h"
#include "disk_controller.h"
#include <string.h>
#include <strings.h>

#define BLOCK 2048U

static FsDirEntry root;
static UINT32 blocks;
static CHAR8 volume[12];
static UINT8 cache[8][BLOCK];
static UINT32 tags[8];

static UINT32 le32(const UINT8 *p) {
    return p[0] | (p[1] << 8) | (p[2] << 16) | ((UINT32)p[3] << 24);
}

static const UINT8 *ReadBlock(UINT32 lba) {
    if (lba >= blocks) return NULL;
    unsigned slot = lba % 8;
    if (tags[slot] != lba) {
        tags[slot] = ~0U;
        if (!DiskReadCdBlock(lba, cache[slot])) return NULL;
        tags[slot] = lba;
    }
    return cache[slot];
}

// ISO 9660 primary directory records have an unaligned, dual-endian extent
// and size. Use the little-endian copies and validate against the volume.
static BOOLEAN Decode(const UINT8 *r, FsDirEntry *e) {
    if (r[0] < 34 || !r[32] || 33U + r[32] > r[0] ||
        r[26] || r[27] || (r[25] & 0x80)) return FALSE;
    UINT64 start = (UINT64)le32(r + 2) + r[1];
    UINT32 size = le32(r + 10);
    if (start + ((UINT64)size + BLOCK - 1) / BLOCK > blocks) return FALSE;
    memset(e, 0, sizeof(*e));
    e->IsCd = TRUE;
    e->Drive = 2 + FsFatCount();
    e->FirstCluster = (UINT32)start;
    e->FileSize = size;
    e->IsDirectory = !!(r[25] & 2);
    e->Attributes = (e->IsDirectory ? 0x11 : 0x21) | ((r[25] & 1) ? 2 : 0);
    if (r[18] >= 80 && r[18] <= 207) {
        e->WriteDate = ((r[18] - 80) << 9) | (r[19] << 5) | r[20];
        e->WriteTime = (r[21] << 11) | (r[22] << 5) | (r[23] >> 1);
    }
    if (r[32] == 1 && !r[33]) {
        e->Name[0] = e->LongName[0] = '/';
        return TRUE;
    }
    unsigned n = 0;
    while (n < r[32] && r[33+n] != ';') {
        UINT8 c = r[33+n];
        if (!c || c == '/' || c == '\\' || c == ':') return FALSE;
        e->LongName[n++] = c;
    }
    while (n && e->LongName[n-1] == '.') e->LongName[--n] = 0;
    if (!n) return FALSE;
    memcpy(e->Name, e->LongName, n > 12 ? 12 : n);
    return TRUE;
}

BOOLEAN IsoMount(BOOLEAN bootCd) {
    UINT8 descriptor[BLOCK];
    blocks = 0;
    memset(tags, 0xff, sizeof(tags));
    for (unsigned device = 0; device < DiskCdSlots(); ++device) {
        if (!DiskSelectCd(device)) continue;
        for (UINT32 lba = 16; lba < 80; ++lba) {
            // Retry once for unit attention following media insertion.
            if (!DiskReadCdBlock(lba, descriptor) && !DiskReadCdBlock(lba, descriptor)) break;
            if (memcmp(descriptor + 1, "CD001", 5) || descriptor[6] != 1 ||
                descriptor[0] == 255) break;
            if (descriptor[0] != 1) continue;
            // On optical startup skip ordinary data discs in earlier drives.
            // The boot image builder sets the ISO system identifier at byte 8.
            if (bootCd && memcmp(descriptor + 8, "EFI64DOS                        ", 32)) break;
            if (descriptor[128] || descriptor[129] != 8) break;
            blocks = le32(descriptor + 80);
            // The root identifier is a single NUL rather than a file name.
            UINT8 *record = descriptor + 156;
            if (record[32] != 1 || record[33]) { blocks = 0; break; }
            if (blocks <= lba || !Decode(record, &root) || !root.IsDirectory ||
                !root.FileSize || !ReadBlock(root.FirstCluster)) {
                blocks = 0;
                break;
            }
            memcpy(volume, descriptor + 40, 11);
            volume[11] = 0;
            for (int i = 10; i >= 0 && volume[i] == ' '; --i) volume[i] = 0;
            return TRUE;
        }
    }
    return FALSE;
}

UINT32 IsoBlocks(void) { return blocks; }

BOOLEAN IsoLabel(CHAR8 label[12]) {
    if (!blocks) return FALSE;
    memcpy(label, volume, sizeof(volume));
    return TRUE;
}

static UINT32 Scan(const FsDirEntry *dir, const char *name, unsigned length,
                   FsDirEntry *out, UINT32 capacity) {
    if (!dir->IsCd || !dir->IsDirectory || !capacity) return 0;
    UINT32 count = 0, remaining = dir->FileSize;
    for (UINT32 block = dir->FirstCluster; remaining; ++block) {
        const UINT8 *data = ReadBlock(block);
        if (!data) return 0;
        unsigned limit = remaining < BLOCK ? remaining : BLOCK;
        remaining -= limit;
        for (unsigned i = 0; i < limit && data[i]; i += data[i]) {
            const UINT8 *r = data + i;
            if (r[0] > limit - i || r[0] < 34) return 0;
            if (r[32] == 1 && r[33] <= 1) continue;
            if (!Decode(r, &out[count])) continue;
            const char *file = (const char *)out[count].LongName;
            if (name && (strlen(file) != length || strncasecmp(file, name, length))) continue;
            if (++count == capacity) return count;
        }
    }
    return count;
}

BOOLEAN IsoFind(const char *path, FsDirEntry *entry) {
    if (!blocks) return FALSE;
    *entry = root;
    entry->Drive = 2 + FsFatCount();
    while (*path) {
        const char *end = strchr(path, '/');
        unsigned length = end ? (unsigned)(end - path) : strlen(path);
        FsDirEntry parent = *entry;
        if (!Scan(&parent, path, length, entry, 1)) return FALSE;
        if (!end) break;
        path = end + 1;
    }
    return TRUE;
}

UINT32 IsoList(const FsDirEntry *dir, FsDirEntry *entries, UINT32 capacity) {
    return Scan(dir, NULL, 0, entries, capacity);
}

UINT32 IsoRead(const FsDirEntry *entry, UINT32 offset, void *buffer, UINT32 length) {
    if (!entry->IsCd || entry->IsDirectory || offset >= entry->FileSize) return 0;
    if (length > entry->FileSize - offset) length = entry->FileSize - offset;
    UINT32 done = 0;
    while (done < length) {
        const UINT8 *data = ReadBlock(entry->FirstCluster + offset / BLOCK);
        if (!data) break;
        UINT32 n = BLOCK - offset % BLOCK;
        if (n > length - done) n = length - done;
        memcpy((UINT8 *)buffer + done, data + offset % BLOCK, n);
        offset += n;
        done += n;
    }
    return done;
}
