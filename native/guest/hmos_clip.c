#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct OH_Pasteboard OH_Pasteboard;
typedef struct OH_UdmfData OH_UdmfData;
typedef struct OH_UdmfRecord OH_UdmfRecord;
typedef struct OH_UdsPlainText OH_UdsPlainText;

static OH_Pasteboard *(*p_PB_Create)(void);
static void (*p_PB_Destroy)(OH_Pasteboard *);
static bool (*p_PB_HasData)(OH_Pasteboard *);
static OH_UdmfData *(*p_PB_GetData)(OH_Pasteboard *, int *);
static int (*p_PB_SetData)(OH_Pasteboard *, OH_UdmfData *);

static OH_UdmfData *(*p_Data_Create)(void);
static void (*p_Data_Destroy)(OH_UdmfData *);
static int (*p_Data_AddRecord)(OH_UdmfData *, OH_UdmfRecord *);
static OH_UdmfRecord **(*p_Data_GetRecords)(OH_UdmfData *, unsigned int *);

static OH_UdmfRecord *(*p_Rec_Create)(void);
static int (*p_Rec_AddPlainText)(OH_UdmfRecord *, OH_UdsPlainText *);
static int (*p_Rec_GetPlainText)(OH_UdmfRecord *, OH_UdsPlainText *);

static OH_UdsPlainText *(*p_PT_Create)(void);
static void (*p_PT_Destroy)(OH_UdsPlainText *);
static int (*p_PT_SetContent)(OH_UdsPlainText *, const char *);
static const char *(*p_PT_GetContent)(OH_UdsPlainText *);

static void *dlopen_try(const char *const *paths) {
    for (int i = 0; paths[i]; i++) {
        void *h = dlopen(paths[i], RTLD_NOW | RTLD_GLOBAL);
        if (h) return h;
    }
    return NULL;
}

static int load_libs(void) {
    const char *pb_paths[] = {
        "/system/lib64/ndk/libpasteboard.so",
        "libpasteboard.so",
        NULL
    };
    const char *ud_paths[] = {
        "/system/lib64/ndk/libudmf.so",
        "libudmf.so",
        NULL
    };
    void *pb = dlopen_try(pb_paths);
    void *ud = dlopen_try(ud_paths);
    if (!pb || !ud) {
        fprintf(stderr, "hmos-clip: dlopen failed (pb=%p ud=%p): %s\n", pb, ud, dlerror());
        return -1;
    }
    p_PB_Create = dlsym(pb, "OH_Pasteboard_Create");
    p_PB_Destroy = dlsym(pb, "OH_Pasteboard_Destroy");
    p_PB_HasData = dlsym(pb, "OH_Pasteboard_HasData");
    p_PB_GetData = dlsym(pb, "OH_Pasteboard_GetData");
    p_PB_SetData = dlsym(pb, "OH_Pasteboard_SetData");

    p_Data_Create = dlsym(ud, "OH_UdmfData_Create");
    p_Data_Destroy = dlsym(ud, "OH_UdmfData_Destroy");
    p_Data_AddRecord = dlsym(ud, "OH_UdmfData_AddRecord");
    p_Data_GetRecords = dlsym(ud, "OH_UdmfData_GetRecords");

    p_Rec_Create = dlsym(ud, "OH_UdmfRecord_Create");
    p_Rec_AddPlainText = dlsym(ud, "OH_UdmfRecord_AddPlainText");
    p_Rec_GetPlainText = dlsym(ud, "OH_UdmfRecord_GetPlainText");

    p_PT_Create = dlsym(ud, "OH_UdsPlainText_Create");
    p_PT_Destroy = dlsym(ud, "OH_UdsPlainText_Destroy");
    p_PT_SetContent = dlsym(ud, "OH_UdsPlainText_SetContent");
    p_PT_GetContent = dlsym(ud, "OH_UdsPlainText_GetContent");

    if (!p_PB_Create || !p_PB_GetData || !p_PB_SetData || !p_Data_Create ||
        !p_Data_GetRecords || !p_Rec_Create || !p_Rec_AddPlainText || !p_Rec_GetPlainText ||
        !p_PT_Create || !p_PT_SetContent || !p_PT_GetContent) {
        fprintf(stderr, "hmos-clip: missing required pasteboard/udmf symbols\n");
        return -1;
    }
    return 0;
}

static char *read_stdin_all(size_t *out_len) {
    size_t cap = 4096, len = 0;
    char *buf = malloc(cap);
    if (!buf) return NULL;
    for (;;) {
        if (len + 1024 > cap) {
            cap *= 2;
            if (cap > 4 * 1024 * 1024) break;
            char *nb = realloc(buf, cap);
            if (!nb) break;
            buf = nb;
        }
        size_t r = fread(buf + len, 1, cap - len - 1, stdin);
        len += r;
        if (r == 0) break;
    }
    buf[len] = '\0';
    *out_len = len;
    return buf;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: hmos-clip set|get\n");
        return 1;
    }
    if (load_libs() != 0) return 2;

    OH_Pasteboard *pb = p_PB_Create();
    if (!pb) {
        fprintf(stderr, "hmos-clip: OH_Pasteboard_Create failed\n");
        return 3;
    }

    int rc = 0;
    if (strcmp(argv[1], "set") == 0) {
        size_t len = 0;
        char *text = read_stdin_all(&len);
        if (!text) { rc = 4; goto out; }
        OH_UdmfData *data = p_Data_Create();
        OH_UdmfRecord *rec = p_Rec_Create();
        OH_UdsPlainText *pt = p_PT_Create();
        if (!data || !rec || !pt) {
            free(text);
            rc = 5;
            goto out;
        }
        p_PT_SetContent(pt, text);
        p_Rec_AddPlainText(rec, pt);
        p_Data_AddRecord(data, rec);
        int st = p_PB_SetData(pb, data);
        if (st != 0) {
            fprintf(stderr, "hmos-clip: SetData failed rc=%d\n", st);
            rc = 6;
        }
        p_PT_Destroy(pt);
        if (p_Data_Destroy) p_Data_Destroy(data);
        free(text);
    } else if (strcmp(argv[1], "get") == 0) {
        if (p_PB_HasData && !p_PB_HasData(pb)) {
            goto out;
        }
        int st = 0;
        OH_UdmfData *data = p_PB_GetData(pb, &st);
        if (!data || st != 0) {
            fprintf(stderr, "hmos-clip: GetData failed rc=%d\n", st);
            rc = 7;
            goto out;
        }
        unsigned int count = 0;
        OH_UdmfRecord **recs = p_Data_GetRecords(data, &count);
        for (unsigned int i = 0; recs && i < count; i++) {
            OH_UdsPlainText *pt = p_PT_Create();
            if (p_Rec_GetPlainText(recs[i], pt) == 0) {
                const char *s = p_PT_GetContent(pt);
                if (s && s[0]) {
                    fputs(s, stdout);
                    p_PT_Destroy(pt);
                    break;
                }
            }
            p_PT_Destroy(pt);
        }
        if (p_Data_Destroy) p_Data_Destroy(data);
    } else {
        fprintf(stderr, "usage: hmos-clip set|get\n");
        rc = 1;
    }

out:
    if (p_PB_Destroy) p_PB_Destroy(pb);
    return rc;
}
