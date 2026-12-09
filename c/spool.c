#define _GNU_SOURCE

#include "bridge.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

enum { KEY_LENGTH = 96, IO_BLOCK = 16384 };

struct SpoolPool {
    int directory;
    uint8_t *buffer;
    size_t used;
    size_t reservations;
};

struct Spool {
    SpoolPool *pool;
    char *key;
    int fd;
    size_t expected;
    size_t length;
    size_t retained;
    uint8_t *memory;
    size_t capacity;
    int ready;
    int disk_ready;
    int digest_ready;
    EVP_MD_CTX *md5;
    uint8_t digest[16];
};

static int spool_error(BridgeError *error, const char *reason)
{
    return bridge_error(error, "附件暂存", 0, 0, reason);
}

static int valid_key(const char *key)
{
    size_t length = strlen(key);
    if (!length || length > KEY_LENGTH)
        return 0;
    for (size_t i = 0; i < length; i++) {
        unsigned char value = (unsigned char)key[i];
        if (!(value >= 'a' && value <= 'z') && !(value >= '0' && value <= '9') && value != '-')
            return 0;
    }
    return 1;
}

static void filename(char result[KEY_LENGTH + 7], const char *key, int ready)
{
    snprintf(result, KEY_LENGTH + 7, "%s%s", key, ready ? ".ready" : ".part");
}

SpoolPool *spool_pool_open(const char *private_directory, BridgeError *error)
{
    int fd = open(private_directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    struct stat status;
    if (fd < 0 || fstat(fd, &status) < 0 || (status.st_mode & 0077) || status.st_uid != geteuid()) {
        if (fd >= 0)
            close(fd);
        spool_error(error, "附件暂存目录无法安全打开");
        return NULL;
    }
    SpoolPool *pool = calloc(1, sizeof *pool);
    if (!pool) {
        close(fd);
        spool_error(error, "无法分配附件缓存");
        return NULL;
    }
    pool->directory = fd;
    return pool;
}

void spool_pool_close(SpoolPool *pool)
{
    if (!pool)
        return;
    free(pool->buffer);
    close(pool->directory);
    free(pool);
}

static int file_offset(size_t value, off_t *result)
{
    *result = (off_t)value;
    return *result >= 0 && (uintmax_t)*result == value ? 0 : -1;
}

static int disk_read(int fd, size_t at, void *data, size_t length)
{
    uint8_t *cursor = data;
    while (length) {
        off_t offset;
        if (file_offset(at, &offset) < 0)
            return -1;
        size_t size = length > (size_t)SSIZE_MAX ? (size_t)SSIZE_MAX : length;
        ssize_t read_count = pread(fd, cursor, size, offset);
        if (read_count < 0 && errno == EINTR)
            continue;
        if (read_count <= 0)
            return -1;
        cursor += (size_t)read_count;
        at += (size_t)read_count;
        length -= (size_t)read_count;
    }
    return 0;
}

static int disk_write(int fd, size_t at, const void *data, size_t length)
{
    const uint8_t *cursor = data;
    while (length) {
        off_t offset;
        if (file_offset(at, &offset) < 0)
            return -1;
        size_t size = length > (size_t)SSIZE_MAX ? (size_t)SSIZE_MAX : length;
        ssize_t written = pwrite(fd, cursor, size, offset);
        if (written < 0 && errno == EINTR)
            continue;
        if (written <= 0)
            return -1;
        cursor += (size_t)written;
        at += (size_t)written;
        length -= (size_t)written;
    }
    return 0;
}

static int equals_prefix(const Spool *spool, const uint8_t *data, size_t length)
{
    size_t offset = spool->length;
    uint8_t block[IO_BLOCK];
    while (length) {
        size_t count = length < sizeof block ? length : sizeof block;
        if (disk_read(spool->fd, offset, block, count) < 0 || memcmp(block, data, count) != 0)
            return 0;
        data += count;
        offset += count;
        length -= count;
    }
    return 1;
}

static int detach_working_file(int directory, const char *name, int fd)
{
    if (unlinkat(directory, name, 0) == 0)
        return 0;

    /* Retry only while the directory entry still identifies our empty file. */
    struct stat opened, entry;
    if (fstat(fd, &opened) < 0 || !S_ISREG(opened.st_mode) || opened.st_uid != geteuid() ||
        (opened.st_mode & 0077) || opened.st_size != 0)
        return -1;
    if (opened.st_nlink == 0)
        return 0;
    if (opened.st_nlink != 1 || fstatat(directory, name, &entry, AT_SYMLINK_NOFOLLOW) < 0 ||
        entry.st_dev != opened.st_dev || entry.st_ino != opened.st_ino || entry.st_nlink != 1)
        return -1;
    return unlinkat(directory, name, 0);
}

static int open_transient(int directory)
{
    int fd = openat(directory, ".", O_TMPFILE | O_EXCL | O_RDWR | O_CLOEXEC, 0600);
    if (fd >= 0)
        return fd;
    uint8_t random[16];
    if (RAND_bytes(random, sizeof random) != 1)
        return -1;
    char name[sizeof ".working-" + 2 * sizeof random];
    memcpy(name, ".working-", sizeof ".working-" - 1);
    static const char hex[] = "0123456789abcdef";
    size_t start = sizeof ".working-" - 1;
    for (size_t i = 0; i < sizeof random; i++) {
        name[start + i * 2] = hex[random[i] >> 4];
        name[start + i * 2 + 1] = hex[random[i] & 15];
    }
    name[sizeof name - 1] = 0;
    fd = openat(directory, name, O_CREAT | O_EXCL | O_NOFOLLOW | O_RDWR | O_CLOEXEC, 0600);
    if (fd >= 0 && detach_working_file(directory, name, fd) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static void release_memory(Spool *spool)
{
    if (!spool->memory)
        return;
    SpoolPool *pool = spool->pool;
    if (spool->memory + spool->capacity == pool->buffer + pool->used)
        pool->used -= spool->capacity;
    if (!--pool->reservations)
        pool->used = 0;
    spool->memory = NULL;
    spool->capacity = 0;
}

static void reserve_small(Spool *spool)
{
    SpoolPool *pool = spool->pool;
    size_t expected = spool->expected;
    if (spool->fd >= 0 || spool->memory || !expected || expected >= BRIDGE_FILE_CAPACITY ||
        expected > BRIDGE_FILE_CAPACITY - pool->used)
        return;
    if (!pool->buffer)
        pool->buffer = malloc(BRIDGE_FILE_CAPACITY);
    if (pool->buffer) {
        spool->memory = pool->buffer + pool->used;
        spool->capacity = expected;
        pool->used += expected;
        pool->reservations++;
    }
}

static int make_disk(Spool *spool, BridgeError *error)
{
    if (spool->fd >= 0)
        return 0;
    int directory = spool->pool->directory;
    int fd;
    if (spool->key) {
        char name[KEY_LENGTH + 7];
        filename(name, spool->key, 0);
        fd = openat(directory, name, O_CREAT | O_EXCL | O_NOFOLLOW | O_RDWR | O_CLOEXEC, 0600);
    } else {
        fd = open_transient(directory);
    }
    if (fd < 0)
        return spool_error(error, "无法创建文件暂存");
    if (disk_write(fd, 0, spool->memory, spool->length) < 0) {
        close(fd);
        return spool_error(error, "无法保存附件的内存前缀");
    }
    spool->fd = fd;
    spool->retained = spool->length;
    release_memory(spool);
    return 0;
}

static int reopen(Spool *spool, int ready, BridgeError *error)
{
    char name[KEY_LENGTH + 7];
    filename(name, spool->key, ready);
    int fd = openat(spool->pool->directory, name, O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK |
                    (ready ? O_RDONLY : O_RDWR));
    if (fd < 0)
        return errno == ENOENT ? 0 : spool_error(error, "无法打开先前暂存的附件");
    struct stat status;
    if (fstat(fd, &status) < 0 || !S_ISREG(status.st_mode) || status.st_nlink != 1 ||
        status.st_uid != geteuid() || (status.st_mode & 0077) || status.st_size < 0 ||
        (uintmax_t)status.st_size > SIZE_MAX) {
        close(fd);
        return spool_error(error, "已有附件暂存的权限或类型不正确");
    }
    spool->fd = fd;
    spool->retained = (size_t)status.st_size;
    spool->ready = ready;
    spool->disk_ready = ready ? 2 : 0;
    if (ready) {
        if (spool->expected != SIZE_MAX && spool->expected != spool->retained)
            return spool_error(error, "已完成的本地附件长度与源记录不符");
        spool->length = spool->retained;
    }
    return 1;
}

Spool *spool_open(SpoolPool *pool, const char *key, size_t expected, BridgeError *error)
{
    if (!pool || (key && !valid_key(key))) {
        spool_error(error, "附件暂存标识不正确");
        return NULL;
    }
    Spool *spool = calloc(1, sizeof *spool);
    if (!spool) {
        spool_error(error, "无法分配附件状态");
        return NULL;
    }
    spool->pool = pool;
    spool->fd = -1;
    spool->expected = expected;
    if (key) {
        spool->key = strdup(key);
        if (!spool->key) {
            spool_error(error, "无法分配附件暂存标识");
            goto fail;
        }
        int found = reopen(spool, 1, error);
        if (found == 0)
            found = reopen(spool, 0, error);
        if (found < 0)
            goto fail;
    }
    reserve_small(spool);
    return spool;
fail:
    spool_close(spool);
    return NULL;
}

void spool_close(Spool *spool)
{
    if (!spool)
        return;
    if (spool->fd >= 0)
        close(spool->fd);
    release_memory(spool);
    EVP_MD_CTX_free(spool->md5);
    free(spool->key);
    free(spool);
}

int spool_expect(Spool *spool, size_t expected, BridgeError *error)
{
    if (expected == SIZE_MAX)
        return 0;
    if ((spool->expected != SIZE_MAX && spool->expected != expected) ||
        spool->length > expected || (spool->ready && spool->length != expected))
        return spool_error(error, "附件长度与源声明不符");
    spool->expected = expected;
    reserve_small(spool);
    return 0;
}

int spool_append(Spool *spool, const void *data, size_t length, BridgeError *error)
{
    if (spool->ready || (length && !data) || length > SIZE_MAX - spool->length)
        return spool_error(error, "附件追加范围无效");
    if (!length)
        return 0;
    size_t end = spool->length + length;
    if (spool->expected != SIZE_MAX && end > spool->expected)
        return spool_error(error, "收到的附件超出源声明长度");
    if (spool->fd < 0 && end > spool->capacity && make_disk(spool, error) < 0)
        return -1;

    const uint8_t *source = data;
    if (spool->fd >= 0) {
        off_t checked;
        if (file_offset(end, &checked) < 0)
            return spool_error(error, "附件大小超出本地文件偏移范围");
        size_t overlap = spool->retained > spool->length ? spool->retained - spool->length : 0;
        if (overlap > length)
            overlap = length;
        if (overlap && !equals_prefix(spool, source, overlap))
            return spool_error(error, "重新读取的附件前缀与原暂存不符");
        if (disk_write(spool->fd, spool->length + overlap, source + overlap, length - overlap) < 0)
            return spool_error(error, "无法写入附件暂存");
        if (end > spool->retained)
            spool->retained = end;
    } else {
        memcpy(spool->memory + spool->length, source, length);
    }
    if (!spool->md5) {
        spool->md5 = EVP_MD_CTX_new();
        if (!spool->md5 || EVP_DigestInit_ex(spool->md5, EVP_md5(), NULL) != 1)
            return spool_error(error, "无法初始化附件摘要");
    }
    if (EVP_DigestUpdate(spool->md5, source, length) != 1)
        return spool_error(error, "无法更新附件摘要");
    spool->length = end;
    return 0;
}

static int persist_ready(Spool *spool, BridgeError *error)
{
    if (!spool->key || spool->fd < 0 || spool->disk_ready == 2)
        return 0;
    if (!spool->disk_ready) {
        char part[KEY_LENGTH + 7], ready[KEY_LENGTH + 7];
        filename(part, spool->key, 0);
        filename(ready, spool->key, 1);
        if (fdatasync(spool->fd) < 0 || renameat(spool->pool->directory, part, spool->pool->directory, ready) < 0)
            return spool_error(error, "无法确认完整附件已经保存");
        spool->disk_ready = 1;
    }
    if (fsync(spool->pool->directory) < 0)
        return spool_error(error, "无法同步附件暂存目录");
    spool->disk_ready = 2;
    return 0;
}

int spool_seal(Spool *spool, BridgeError *error)
{
    if (spool->length < spool->retained ||
        (spool->expected != SIZE_MAX && spool->length != spool->expected))
        return spool_error(error, "附件长度与源声明不符");
    if (persist_ready(spool, error) < 0)
        return -1;
    spool->ready = 1;
    return 0;
}

int spool_keep(Spool *spool, BridgeError *error)
{
    if (!spool || !spool->key || (!spool->length && spool->fd < 0 && !spool->ready))
        return 0;
    if (make_disk(spool, error) < 0)
        return -1;
    if (spool->ready)
        return persist_ready(spool, error);
    if (fdatasync(spool->fd) < 0 || fsync(spool->pool->directory) < 0)
        return spool_error(error, "无法同步尚未接收完整的附件");
    return 0;
}

int spool_is_ready(const Spool *spool)
{
    return spool->ready;
}

size_t spool_length(const Spool *spool)
{
    return spool->length;
}

const uint8_t *spool_data(const Spool *spool)
{
    return spool->memory;
}

int spool_read_view(const Spool *spool, SpoolReadView *view, BridgeError *error)
{
    *view = (SpoolReadView){0};
    if (!spool->ready)
        return spool_error(error, "附件尚未接收完整");
    if (!spool->length || spool->fd < 0) {
        view->data = spool->length ? spool->memory : (const uint8_t *)"";
    } else {
        void *mapping = mmap(NULL, spool->length, PROT_READ, MAP_PRIVATE, spool->fd, 0);
        if (mapping == MAP_FAILED)
            return spool_error(error, "无法映射本地暂存");
        view->mapping = mapping;
        view->data = mapping;
    }
    view->length = spool->length;
    return 0;
}

void spool_view_close(SpoolReadView *view)
{
    if (view->mapping)
        munmap(view->mapping, view->length);
    *view = (SpoolReadView){0};
}

int spool_read(const Spool *spool, size_t offset, void *output, size_t capacity, size_t *count,
               BridgeError *error)
{
    *count = 0;
    if (offset > spool->length || (capacity && !output))
        return spool_error(error, "附件读取范围无效");
    size_t length = spool->length - offset;
    if (length > capacity)
        length = capacity;
    if (length) {
        if (spool->fd >= 0) {
            if (disk_read(spool->fd, offset, output, length) < 0)
                return spool_error(error, "无法读取附件暂存");
        } else {
            memcpy(output, spool->memory + offset, length);
        }
    }
    *count = length;
    return 0;
}

int spool_md5(Spool *spool, uint8_t digest[16], BridgeError *error)
{
    if (!spool->ready)
        return spool_error(error, "附件尚未接收完整");
    if (!spool->digest_ready) {
        if (!spool->md5) {
            EVP_MD_CTX *context = EVP_MD_CTX_new();
            uint8_t block[IO_BLOCK];
            if (!context || EVP_DigestInit_ex(context, EVP_md5(), NULL) != 1) {
                EVP_MD_CTX_free(context);
                return spool_error(error, "无法初始化附件摘要");
            }
            for (size_t offset = 0, count; offset < spool->length; offset += count) {
                if (spool_read(spool, offset, block, sizeof block, &count, error) < 0 || !count ||
                    EVP_DigestUpdate(context, block, count) != 1) {
                    EVP_MD_CTX_free(context);
                    return spool_error(error, "无法计算已缓存的附件摘要");
                }
            }
            spool->md5 = context;
        }
        unsigned length = 0;
        if (EVP_DigestFinal_ex(spool->md5, spool->digest, &length) != 1 || length != sizeof spool->digest)
            return spool_error(error, "无法完成附件摘要");
        spool->digest_ready = 1;
    }
    memcpy(digest, spool->digest, sizeof spool->digest);
    return 0;
}

int spool_http_read(void *spool, size_t offset, void *output, size_t capacity, size_t *count,
                    BridgeError *error)
{
    return spool_read(spool, offset, output, capacity, count, error);
}

int spool_http_write(void *spool, const uint8_t *data, size_t length, BridgeError *error)
{
    return spool_append(spool, data, length, error);
}

int spool_forget(SpoolPool *pool, const char *key, BridgeError *error)
{
    if (!valid_key(key))
        return spool_error(error, "待清理的附件暂存标识不正确");
    for (int ready = 0; ready <= 1; ready++) {
        char name[KEY_LENGTH + 7];
        filename(name, key, ready);
        if (unlinkat(pool->directory, name, 0) < 0 && errno != ENOENT)
            return spool_error(error, "无法清理已完成的附件暂存");
    }
    return fsync(pool->directory) == 0 ? 0 : spool_error(error, "无法同步清理后的附件目录");
}
