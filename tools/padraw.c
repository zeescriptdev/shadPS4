#include <IOKit/hid/IOHIDManager.h>
#include <CoreFoundation/CoreFoundation.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <mach/mach_time.h>

#define MAXDEV 8
#define NAX 8

typedef struct {
    IOHIDDeviceRef dev;
    uint8_t buf[256];
    long count;
    int ids[256];
    int lastId;
    long lastLen;
    uint8_t last[256];
    int printed;
    int mn[NAX];
    int mx[NAX];
    int seenAx;
} Dev;

static Dev devs[MAXDEV];
static int ndev = 0;
static const char *axn[NAX] = {"L30x","L30y","R30x","R30y","L3Fx","L3Fy","R3Fx","R3Fy"};

static double nowsec(void) {
    static mach_timebase_info_data_t tb;
    if (!tb.denom) mach_timebase_info(&tb);
    return (double)mach_absolute_time() * tb.numer / tb.denom / 1e9;
}

static void upd(Dev *d, int i, int v) {
    if (!(d->seenAx & (1 << i))) { d->mn[i] = d->mx[i] = v; d->seenAx |= 1 << i; return; }
    if (v < d->mn[i]) d->mn[i] = v;
    if (v > d->mx[i]) d->mx[i] = v;
}

static int rd(const uint8_t *r, long len, int id, int *v) {
    if ((id == 0x30 || id == 0x21 || id == 0x31) && len >= 12) {
        v[0] = r[6] | ((r[7] & 0x0F) << 8);
        v[1] = (r[7] >> 4) | (r[8] << 4);
        v[2] = r[9] | ((r[10] & 0x0F) << 8);
        v[3] = (r[10] >> 4) | (r[11] << 4);
        return 1;
    }
    if (id == 0x3F && len >= 12) {
        for (int i = 0; i < 4; i++) v[4 + i] = r[4 + 2 * i] | (r[5 + 2 * i] << 8);
        return 2;
    }
    return 0;
}

static void cb(void *ctx, IOReturn res, void *sender, IOHIDReportType type, uint32_t rid, uint8_t *report, CFIndex len) {
    Dev *d = (Dev *)ctx;
    if (len > 256) len = 256;
    d->count++;
    d->lastId = rid;
    d->lastLen = len;
    memcpy(d->last, report, len);
    d->ids[rid & 0xFF] = 1;
    if (d->printed < 5) {
        d->printed++;
        printf("dev%d raw #%d id=0x%02x len=%ld:", (int)(d - devs), d->printed, rid, (long)len);
        for (long i = 0; i < len; i++) printf(" %02x", report[i]);
        printf("\n");
    }
    int v[NAX];
    int k = rd(report, len, report[0], v);
    if (k == 1) for (int i = 0; i < 4; i++) upd(d, i, v[i]);
    if (k == 2) for (int i = 4; i < 8; i++) upd(d, i, v[i]);
}

int main(int argc, char **argv) {
    double secs = argc > 1 ? atof(argv[1]) : 5;
    if (secs <= 0) secs = 5;
    IOHIDManagerRef m = IOHIDManagerCreate(kCFAllocatorDefault, kIOHIDOptionsTypeNone);
    int vid = 0x057e, pid = 0x2009;
    CFNumberRef cv = CFNumberCreate(NULL, kCFNumberIntType, &vid);
    CFNumberRef cp = CFNumberCreate(NULL, kCFNumberIntType, &pid);
    const void *keys[2] = {CFSTR(kIOHIDVendorIDKey), CFSTR(kIOHIDProductIDKey)};
    const void *vals[2] = {cv, cp};
    CFDictionaryRef match = CFDictionaryCreate(NULL, keys, vals, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    IOHIDManagerSetDeviceMatching(m, match);
    IOHIDManagerScheduleWithRunLoop(m, CFRunLoopGetCurrent(), kCFRunLoopDefaultMode);
    IOReturn r = IOHIDManagerOpen(m, kIOHIDOptionsTypeNone);
    if (r != kIOReturnSuccess) {
        printf("IOHIDManagerOpen failed: 0x%08x%s\n", r, r == kIOReturnNotPermitted ? " (kIOReturnNotPermitted)" : "");
        return 3;
    }
    CFSetRef set = IOHIDManagerCopyDevices(m);
    if (!set || CFSetGetCount(set) == 0) { printf("device 057e:2009 not found\n"); return 2; }
    CFIndex n = CFSetGetCount(set);
    const void *arr[MAXDEV * 4];
    if (n > MAXDEV) n = MAXDEV;
    CFSetGetValues(set, arr);
    for (CFIndex i = 0; i < n; i++) {
        Dev *d = &devs[ndev];
        d->dev = (IOHIDDeviceRef)arr[i];
        d->lastId = -1;
        IOReturn o = IOHIDDeviceOpen(d->dev, kIOHIDOptionsTypeNone);
        CFTypeRef up = IOHIDDeviceGetProperty(d->dev, CFSTR(kIOHIDPrimaryUsagePageKey));
        CFTypeRef us = IOHIDDeviceGetProperty(d->dev, CFSTR(kIOHIDPrimaryUsageKey));
        int upv = 0, usv = 0;
        if (up) CFNumberGetValue(up, kCFNumberIntType, &upv);
        if (us) CFNumberGetValue(us, kCFNumberIntType, &usv);
        printf("dev%d usagePage=0x%x usage=0x%x open=0x%08x%s\n", ndev, upv, usv, o, o == kIOReturnNotPermitted ? " (kIOReturnNotPermitted)" : "");
        if (o != kIOReturnSuccess) continue;
        IOHIDDeviceRegisterInputReportCallback(d->dev, d->buf, sizeof d->buf, cb, d);
        ndev++;
    }
    printf("matched %ld interface(s), opened %d; reading %.1fs\n", (long)n, ndev, secs);
    double t0 = nowsec(), nextp = t0 + 0.1;
    while (nowsec() - t0 < secs) {
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, false);
        if (nowsec() >= nextp) {
            nextp += 0.1;
            for (int i = 0; i < ndev; i++) {
                Dev *d = &devs[i];
                if (d->lastId < 0) continue;
                const uint8_t *b = d->last;
                int id = b[0];
                int v[NAX];
                int k = rd(b, d->lastLen, id, v);
                printf("dev%d id=0x%02x len=%ld", i, id, d->lastLen);
                if (k == 1) printf(" btn30=%02x%02x%02x L=(%d,%d) R=(%d,%d)", b[3], b[4], b[5], v[0], v[1], v[2], v[3]);
                else if (k == 2) printf(" btn3F=%02x%02x hat=%02x L=(%d,%d) R=(%d,%d)", b[1], b[2], b[3], v[4], v[5], v[6], v[7]);
                printf("\n");
            }
        }
    }
    double el = nowsec() - t0;
    printf("--- summary ---\n");
    for (int i = 0; i < ndev; i++) {
        Dev *d = &devs[i];
        printf("dev%d reports=%ld rate=%.1f/s ids:", i, d->count, d->count / el);
        for (int j = 0; j < 256; j++) if (d->ids[j]) printf(" 0x%02x", j);
        if (!d->count) printf(" (zero reports received)");
        printf("\n");
        for (int a = 0; a < NAX; a++)
            if (d->seenAx & (1 << a)) printf("dev%d %s min=%d max=%d\n", i, axn[a], d->mn[a], d->mx[a]);
    }
    return 0;
}
