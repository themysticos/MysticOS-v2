// ata.c - драйвер ATA PIO (LBA28), до 4 устройств (2 канала × 2).
//
//   drive 0 = primary master    (IO 0x1F0, ctrl 0x3F6, select 0xA0)
//   drive 1 = primary slave     (IO 0x1F0, ctrl 0x3F6, select 0xB0)
//   drive 2 = secondary master  (IO 0x170, ctrl 0x376, select 0xA0)
//   drive 3 = secondary slave   (IO 0x170, ctrl 0x376, select 0xB0)
//
// ata_probe_all() определяет, кто реально подключён (ATA IDENTIFY).
#include "ata.h"
#include "io.h"
#include "vbe.h"

// ============================================================
// RAM-диск (virtual disk) из GRUB module2 (apps.img).
// Слот ATA_RAMDRIVE (3) обслуживается из памяти, а не с железа.
// Если модуля нет (vbe_mod_size()==0) — слот ведёт себя как обычный ATA.
// ============================================================
#define ATA_RAMDRIVE 3
static int ata_is_ramdrive(int drive) {
    return drive == ATA_RAMDRIVE && vbe_mod_size() > 0;
}

typedef struct {
    unsigned short io;      // база данных-портов (0x1F0 / 0x170)
    unsigned short ctrl;    // control/alt-status (0x3F6 / 0x376)
    unsigned char  sel;     // drive select бит (0xA0 master, 0xB0 slave)
} ata_ch_t;

static const ata_ch_t CH[ATA_MAX_DRIVES] = {
    { 0x1F0, 0x3F6, 0xE0 },
    { 0x1F0, 0x3F6, 0xF0 },
    { 0x170, 0x376, 0xE0 },
    { 0x170, 0x376, 0xF0 },
};

static int g_drive = 0;
static int g_present[ATA_MAX_DRIVES] = {0, 0, 0, 0};
static unsigned int g_sectors[ATA_MAX_DRIVES] = {0, 0, 0, 0};

void ata_select(int drive) {
    if (drive < 0) drive = 0;
    if (drive >= ATA_MAX_DRIVES) drive = ATA_MAX_DRIVES - 1;
    g_drive = drive;
}
int ata_current(void) { return g_drive; }
int ata_present(int drive) {
    if (drive < 0 || drive >= ATA_MAX_DRIVES) return 0;
    return g_present[drive];
}

// 400ns задержка: 4 чтения alt-status.
static void ata_delay400(const ata_ch_t* c) {
    inb(c->ctrl); inb(c->ctrl); inb(c->ctrl); inb(c->ctrl);
}

// IDENTIFY для устройства. Возвращает 1, если устройство есть и ATA.
// В *out_sectors кладёт число секторов LBA28 (0, если неизвестно).
static int ata_identify(const ata_ch_t* c, unsigned int* out_sectors) {
    // Выбрать устройство.
    outb(c->io + 6, c->sel);
    ata_delay400(c);
    // Обнулить секторный счётчик/регистры.
    outb(c->io + 2, 0);
    outb(c->io + 3, 0);
    outb(c->io + 4, 0);
    outb(c->io + 5, 0);
    // Команда IDENTIFY (0xEC).
    outb(c->io + 7, 0xEC);
    ata_delay400(c);
    unsigned char st = inb(c->io + 7);
    if (st == 0) return 0;              // нет устройства
    // Ждём сброса BSY, затем проверяем DRQ/ERR.
    for (unsigned int t = 0; t < 1000000u; t++) {
        st = inb(c->io + 7);
        if (!(st & 0x80)) break;         // BSY сброшен
    }
    if (st & 0x01) return 0;             // ERR — не ATA
    if (!(st & 0x08)) return 0;          // нет DRQ
    // Прочитать 256 слов IDENTIFY-данных.
    unsigned short id[256];
    for (int i = 0; i < 256; i++) id[i] = inw(c->io);
    // Слова 60..61: LBA28 capacity (в секторах), младшие 28 бит.
    unsigned int cap = ((unsigned int)id[61] << 16) | id[60];
    if (out_sectors) *out_sectors = cap & 0x0FFFFFFFu;
    return 1;
}

void ata_probe_all(void) {
    for (int d = 0; d < ATA_MAX_DRIVES; d++) {
        g_sectors[d] = 0;
        if (ata_is_ramdrive(d)) {
            g_present[d] = 1;
            g_sectors[d] = vbe_mod_size() / 512u;
        } else {
            g_present[d] = ata_identify(&CH[d], &g_sectors[d]);
        }
    }
}

unsigned int ata_total_sectors(int drive) {
    if (drive < 0 || drive >= ATA_MAX_DRIVES) return 0;
    return g_sectors[drive];
}

void ata_read_sector(unsigned int lba, unsigned char* buffer) {
    // RAM-диск: копируем сектор прямо из модуля в памяти.
    if (ata_is_ramdrive(g_drive)) {
        unsigned int off = lba * 512u;
        unsigned int sz = vbe_mod_size();
        const unsigned char* src = (const unsigned char*)vbe_mod_addr();
        for (unsigned int i = 0; i < 512u; i++)
            buffer[i] = (off + i < sz) ? src[off + i] : 0;
        return;
    }
    const ata_ch_t* c = &CH[g_drive];
    for (unsigned int w = 0; inb(c->io + 7) & 0x80; w++) if (w > 1000000u) return;

    outb(c->io + 6, c->sel | ((lba >> 24) & 0x0F));
    ata_delay400(c);
    outb(c->io + 2, 1);
    outb(c->io + 3, (unsigned char)lba);
    outb(c->io + 4, (unsigned char)(lba >> 8));
    outb(c->io + 5, (unsigned char)(lba >> 16));
    outb(c->io + 7, 0x20);

    for (unsigned int t = 0; ; t++) {
        unsigned char st = inb(c->io + 7);
        if (!(st & 0x80) && (st & 0x08)) break;
        if (st & 0x01) return;
        if (t >= 1000000u) return;
    }
    // Быстрое чтение сектора: rep insw (256 слов) вместо цикла inw.
    unsigned short port = c->io;
    unsigned char* dst = buffer;
    unsigned int cnt = 256;
    __asm__ volatile ("cld\n\trep insw"
        : "+D"(dst), "+c"(cnt)
        : "d"(port)
        : "memory");
}

// Прочитать несколько последовательных секторов за одну ATA-команду.
// Быстрее, чем ata_read_sector в цикле (одна команда на count секторов).
void ata_read_sectors(unsigned int lba, unsigned int count, unsigned char* buffer) {
    if (count == 0) return;
    if (count > 255) count = 255;   // ATA PIO: 0 = 256, но берём <=255
    if (ata_is_ramdrive(g_drive)) {
        unsigned int sz = vbe_mod_size();
        const unsigned char* src = (const unsigned char*)vbe_mod_addr();
        for (unsigned int s = 0; s < count; s++) {
            unsigned int off = (lba + s) * 512u;
            unsigned char* dst = buffer + s * 512u;
            for (unsigned int i = 0; i < 512u; i++)
                dst[i] = (off + i < sz) ? src[off + i] : 0;
        }
        return;
    }
    const ata_ch_t* c = &CH[g_drive];
    for (unsigned int w = 0; inb(c->io + 7) & 0x80; w++) if (w > 1000000u) return;
    outb(c->io + 6, c->sel | ((lba >> 24) & 0x0F));
    ata_delay400(c);
    outb(c->io + 2, (unsigned char)count);   // число секторов
    outb(c->io + 3, (unsigned char)lba);
    outb(c->io + 4, (unsigned char)(lba >> 8));
    outb(c->io + 5, (unsigned char)(lba >> 16));
    outb(c->io + 7, 0x20);
    for (unsigned int s = 0; s < count; s++) {
        for (unsigned int t = 0; ; t++) {
            unsigned char st = inb(c->io + 7);
            if (!(st & 0x80) && (st & 0x08)) break;
            if (st & 0x01) return;
            if (t >= 1000000u) return;
        }
        unsigned short port = c->io;
        unsigned char* dst = buffer + s * 512u;
        unsigned int cnt = 256;
        __asm__ volatile ("cld\n\trep insw" : "+D"(dst), "+c"(cnt) : "d"(port) : "memory");
    }
}

void ata_write_sector(unsigned int lba, const unsigned char* buffer) {
    if (ata_is_ramdrive(g_drive)) {
        unsigned int off = lba * 512u;
        unsigned int sz = vbe_mod_size();
        unsigned char* dst = (unsigned char*)vbe_mod_addr();
        for (unsigned int i = 0; i < 512u; i++)
            if (off + i < sz) dst[off + i] = buffer[i];
        return;
    }
    const ata_ch_t* c = &CH[g_drive];
    for (unsigned int w = 0; inb(c->io + 7) & 0x80; w++) if (w > 1000000u) return;

    outb(c->io + 6, c->sel | ((lba >> 24) & 0x0F));
    ata_delay400(c);
    outb(c->io + 2, 1);
    outb(c->io + 3, (unsigned char)lba);
    outb(c->io + 4, (unsigned char)(lba >> 8));
    outb(c->io + 5, (unsigned char)(lba >> 16));
    outb(c->io + 7, 0x30);

    for (unsigned int t = 0; ; t++) {
        unsigned char st = inb(c->io + 7);
        if (!(st & 0x80) && (st & 0x08)) break;
        if (st & 0x01) return;
        if (t >= 1000000u) return;
    }
    for (int i = 0; i < 256; i++) {
        outw(c->io, buffer[i * 2] | (buffer[i * 2 + 1] << 8));
    }
    for (unsigned int t = 0; ; t++) {
        if (!(inb(c->io + 7) & 0x80)) break;
        if (t >= 1000000u) return;
    }
}

// Записать несколько последовательных секторов за одну ATA-команду.
void ata_write_sectors(unsigned int lba, unsigned int count, const unsigned char* buffer) {
    if (count == 0) return;
    if (count > 255) count = 255;   // ATA PIO: 0 = 256, но берём <=255
    if (ata_is_ramdrive(g_drive)) {
        unsigned int sz = vbe_mod_size();
        unsigned char* dst = (unsigned char*)vbe_mod_addr();
        for (unsigned int s = 0; s < count; s++) {
            unsigned int off = (lba + s) * 512u;
            const unsigned char* src = buffer + s * 512u;
            for (unsigned int i = 0; i < 512u; i++)
                if (off + i < sz) dst[off + i] = src[i];
        }
        return;
    }
    const ata_ch_t* c = &CH[g_drive];
    for (unsigned int w = 0; inb(c->io + 7) & 0x80; w++) if (w > 1000000u) return;
    outb(c->io + 6, c->sel | ((lba >> 24) & 0x0F));
    ata_delay400(c);
    outb(c->io + 2, (unsigned char)count);   // число секторов
    outb(c->io + 3, (unsigned char)lba);
    outb(c->io + 4, (unsigned char)(lba >> 8));
    outb(c->io + 5, (unsigned char)(lba >> 16));
    outb(c->io + 7, 0x30);                    // WRITE SECTORS
    for (unsigned int s = 0; s < count; s++) {
        for (unsigned int t = 0; ; t++) {
            unsigned char st = inb(c->io + 7);
            if (!(st & 0x80) && (st & 0x08)) break;
            if (st & 0x01) return;
            if (t >= 1000000u) return;
        }
        const unsigned char* src = buffer + s * 512u;
        for (int i = 0; i < 256; i++) {
            outw(c->io, src[i * 2] | (src[i * 2 + 1] << 8));
        }
    }
    // Дождаться завершения последнего сектора.
    for (unsigned int t = 0; ; t++) {
        if (!(inb(c->io + 7) & 0x80)) break;
        if (t >= 1000000u) return;
    }
}
