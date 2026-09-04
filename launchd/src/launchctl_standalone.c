/*
 * Standalone launchctl bootstrap frontend for the pre-XPC Apple launchd.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Expat reads XML; liblaunch supplies the object model and daemon protocol.
 * Supported plist values: dictionaries, arrays, strings, integers, booleans.
 * Unsupported values and malformed input fail before any job is submitted.
 */
#include "launch.h"
#include <expat.h>
#include <sys/stat.h>
#include <sys/mount.h>
#include "hfs_mount.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <ctype.h>

struct frame {
    launch_data_t value;
    char *key;
    char text[8192];
    size_t length;
    enum { PLIST, DICT, ARRAY, KEY, STRING, INTEGER, BOOL_TRUE, BOOL_FALSE } type;
};
struct parser {
    XML_Parser xml;
    struct frame frames[32];
    unsigned depth;
    launch_data_t root;
    const char *error;
    int seen_plist;
};

static void fail(struct parser *p, const char *message)
{
    p->error = message;
    XML_StopParser(p->xml, XML_FALSE);
}

static void start(void *context, const char *name, const char **attrs)
{
    struct parser *p = context;
    if (p->depth == 32) { fail(p, "plist nesting exceeds 32"); return; }
    if (!p->depth && (p->seen_plist++ || strcmp(name, "plist"))) {
        fail(p, "expected one plist element"); return;
    }
    struct frame *f = &p->frames[p->depth++];
    memset(f, 0, sizeof(*f));
    if (!strcmp(name, "plist") && p->depth == 1) f->type = PLIST;
    else if (!strcmp(name, "dict")) f->type = DICT;
    else if (!strcmp(name, "array")) f->type = ARRAY;
    else if (!strcmp(name, "key")) f->type = KEY;
    else if (!strcmp(name, "string")) f->type = STRING;
    else if (!strcmp(name, "integer")) f->type = INTEGER;
    else if (!strcmp(name, "true")) f->type = BOOL_TRUE;
    else if (!strcmp(name, "false")) f->type = BOOL_FALSE;
    else { fail(p, "unsupported plist element"); return; }
    if (attrs[0] && !(f->type == PLIST && !strcmp(attrs[0], "version") &&
                     !strcmp(attrs[1], "1.0") && !attrs[2])) {
        fail(p, "unsupported attributes"); return;
    }
    if (p->depth > 1) {
        struct frame *parent = f - 1;
        if (parent->type != DICT && parent->type != ARRAY && parent->type != PLIST) {
            fail(p, "child of scalar value"); return;
        }
        if ((f->type == KEY && (parent->type != DICT || parent->key)) ||
            (parent->type == DICT && f->type != KEY && !parent->key) ||
            (parent->type == PLIST && (f->type != DICT || p->root))) {
            fail(p, "invalid dictionary or plist structure"); return;
        }
    }
    if (f->type == DICT || f->type == ARRAY) {
        f->value = launch_data_alloc(f->type == DICT ? LAUNCH_DATA_DICTIONARY : LAUNCH_DATA_ARRAY);
        if (!f->value) fail(p, "out of memory");
    }
}

static void chars(void *context, const char *text, int length)
{
    struct parser *p = context;
    if (!p->depth || p->error) return;
    struct frame *f = &p->frames[p->depth - 1];
    if (f->type != KEY && f->type != STRING && f->type != INTEGER) {
        for (int i = 0; i < length; ++i)
            if (!isspace((unsigned char)text[i])) { fail(p, "unexpected text"); return; }
        return;
    }
    if (f->length + length >= sizeof(f->text)) { fail(p, "plist scalar too long"); return; }
    memcpy(f->text + f->length, text, length);
    f->length += length;
    f->text[f->length] = 0;
}

static void end(void *context, const char *name)
{
    (void)name;
    struct parser *p = context;
    if (p->error) return;
    struct frame *f = &p->frames[p->depth - 1];
    if (f->type == DICT && f->key) { fail(p, "dictionary key has no value"); return; }
    if (f->type == PLIST) {
        if (!p->root) fail(p, "empty plist");
        else p->depth--;
        return;
    }
    struct frame *parent = f - 1;
    if (f->type == KEY) {
        if (launch_data_dict_lookup(parent->value, f->text)) { fail(p, "duplicate dictionary key"); return; }
        parent->key = strdup(f->text);
        if (!parent->key) { fail(p, "out of memory"); return; }
        p->depth--;
        return;
    }
    if (f->type == STRING) f->value = launch_data_new_string(f->text);
    else if (f->type == BOOL_TRUE || f->type == BOOL_FALSE) f->value = launch_data_new_bool(f->type == BOOL_TRUE);
    else if (f->type == INTEGER) {
        char *tail;
        errno = 0;
        long long n = strtoll(f->text, &tail, 10);
        if (!f->length || tail == f->text || *tail || errno) { fail(p, "invalid integer"); return; }
        f->value = launch_data_new_integer(n);
    }
    if (!f->value) { fail(p, "out of memory"); return; }
    if (parent->type == DICT) {
        launch_data_dict_insert(parent->value, f->value, parent->key);
        free(parent->key);
        parent->key = NULL;
    } else if (parent->type == ARRAY) {
        launch_data_array_set_index(parent->value, f->value, launch_data_array_get_count(parent->value));
    } else p->root = f->value;
    f->value = NULL;
    p->depth--;
}

static void entity(void *context, const char *name, int parameter, const char *value,
                   int length, const char *base, const char *system, const char *public, const char *notation)
{
    (void)name; (void)parameter; (void)value; (void)length; (void)base;
    (void)system; (void)public; (void)notation;
    fail(context, "entity declarations are unsupported");
}

static launch_data_t read_plist(const char *path)
{
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) { perror(path); return NULL; }
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size > 1024 * 1024) {
        fprintf(stderr, "%s: expected regular plist of at most 1 MiB\n", path);
        close(fd); return NULL;
    }
    struct parser *p = calloc(1, sizeof(*p));
    if (!p) { close(fd); return NULL; }
    p->xml = XML_ParserCreate(NULL);
    if (!p->xml) { free(p); close(fd); return NULL; }
    XML_SetUserData(p->xml, p);
    XML_SetElementHandler(p->xml, start, end);
    XML_SetCharacterDataHandler(p->xml, chars);
    XML_SetEntityDeclHandler(p->xml, entity);
    XML_SetParamEntityParsing(p->xml, XML_PARAM_ENTITY_PARSING_NEVER);
    char buffer[4096];
    ssize_t n;
    size_t total = 0;
    do {
        n = read(fd, buffer, sizeof(buffer));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 || (total += n) > 1024 * 1024) { p->error = "read failed or plist too large"; break; }
        if (XML_Parse(p->xml, buffer, (int)n, n == 0) == XML_STATUS_ERROR) {
            if (!p->error) p->error = XML_ErrorString(XML_GetErrorCode(p->xml));
            break;
        }
    } while (n);
    close(fd);
    if (p->error) fprintf(stderr, "%s: %s\n", path, p->error);
    launch_data_t result = p->error ? NULL : p->root;
    if (p->error && p->root) launch_data_free(p->root);
    for (unsigned i = 0; i < p->depth; ++i) {
        free(p->frames[i].key);
        if (p->frames[i].value) launch_data_free(p->frames[i].value);
    }
    XML_ParserFree(p->xml);
    free(p);
    return result;
}

static int load(const char *path, int check_only)
{
    launch_data_t job = read_plist(path);
    if (!job) return 1;
    launch_data_t label = launch_data_dict_lookup(job, LAUNCH_JOBKEY_LABEL);
    if (!label || launch_data_get_type(label) != LAUNCH_DATA_STRING || !*launch_data_get_string(label)) {
        fprintf(stderr, "%s: missing string Label\n", path);
        launch_data_free(job); return 1;
    }
    if (check_only) { launch_data_free(job); return 0; }
    launch_data_t request = launch_data_alloc(LAUNCH_DATA_DICTIONARY);
    launch_data_dict_insert(request, job, LAUNCH_KEY_SUBMITJOB);
    launch_data_t response = launch_msg(request);
    int error = response ? (launch_data_get_type(response) == LAUNCH_DATA_ERRNO ?
                           launch_data_get_errno(response) : EPROTO) : (errno ? errno : EIO);
    if (error) fprintf(stderr, "%s: submit failed: %s\n", path, strerror(error));
    else printf("launchctl: loaded %s\n", launch_data_get_string(label));
    if (response) launch_data_free(response);
    launch_data_free(request);
    return error != 0;
}

static void list_job(launch_data_t job, const char *label, void *context)
{
    (void)context;
    launch_data_t pid = launch_data_dict_lookup(job, LAUNCH_JOBKEY_PID);
    launch_data_t status = launch_data_dict_lookup(job, LAUNCH_JOBKEY_LASTEXITSTATUS);
    printf("%lld\t%lld\t%s\n", pid ? launch_data_get_integer(pid) : 0,
           status ? launch_data_get_integer(status) : 0, label);
}

static int prepare_root(void)
{
    struct statfs fs;
    if (statfs("/", &fs)) { perror("statfs root"); return 1; }
    if (!(fs.f_flags & MNT_RDONLY)) return 0;
    /* This bootstrap owns only the fresh, embedded HFS RAM disk. */
    struct stat root, device;
    if (stat("/", &root) || stat("/dev/md0", &device)) {
        perror("launchctl: identify RAM root"); return 1;
    }
    if (strcmp(fs.f_fstypename, "hfs") || !S_ISBLK(device.st_mode) || root.st_dev != device.st_rdev) {
        fprintf(stderr, "launchctl: unsupported read-only root %s (%s)\n",
                fs.f_mntfromname, fs.f_fstypename);
        return 1;
    }
    struct hfs_mount_args args = {
        .fspec = "/dev/md0",
        .hfs_uid = (uid_t)-1, .hfs_gid = (gid_t)-1, .hfs_mask = (mode_t)-1,
        .hfs_encoding = (u_int32_t)-1,
    };
    if (mount("hfs", "/", MNT_UPDATE, &args)) {
        perror("launchctl: remount root writable"); return 1;
    }
    puts("launchctl: HFS RAM root is writable");
    return 0;
}

int main(int argc, char **argv)
{
    if (argc >= 2 && !strcmp(argv[1], "bootstrap")) {
        if (prepare_root()) return 1;
        const char *directory = "/System/Library/LaunchDaemons";
        DIR *dir = opendir(directory);
        if (!dir) { perror(directory); return 1; }
        struct dirent *entry;
        int result = 0;
        while ((entry = readdir(dir))) {
            size_t len = strlen(entry->d_name);
            if (len < 7 || strcmp(entry->d_name + len - 6, ".plist")) continue;
            char path[1024];
            int n = snprintf(path, sizeof(path), "%s/%s", directory, entry->d_name);
            if (n < 0 || (size_t)n >= sizeof(path)) { result = 1; continue; }
            result |= load(path, 0);
        }
        closedir(dir);
        return result;
    }
    if (argc == 3 && (!strcmp(argv[1], "load") || !strcmp(argv[1], "check")))
        return load(argv[2], !strcmp(argv[1], "check"));
    if (argc == 2 && !strcmp(argv[1], "list")) {
        launch_data_t request = launch_data_new_string(LAUNCH_KEY_GETJOBS);
        launch_data_t response = launch_msg(request);
        launch_data_free(request);
        if (!response || launch_data_get_type(response) != LAUNCH_DATA_DICTIONARY) {
            fprintf(stderr, "launchctl: GetJobs failed\n");
            if (response) launch_data_free(response);
            return 1;
        }
        printf("PID\tStatus\tLabel\n");
        launch_data_dict_iterate(response, list_job, NULL);
        launch_data_free(response);
        return 0;
    }
    fprintf(stderr, "usage: launchctl bootstrap | list | load path | check path\n");
    return 1;
}
