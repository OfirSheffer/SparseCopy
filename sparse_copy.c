#define _POSIX_C_SOURCE 200809L
#define _FILE_OFFSET_BITS 64

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

enum { MIN_BUF = 64, DEFAULT_BUF = 4096, MAX_BUF = 1048576 };

/* A signal may interrupt read before any bytes arrive. Zero means EOF. */
static ssize_t read_retry(int fd, void *buf, size_t size)
{
    ssize_t n;
    do {
        n = read(fd, buf, size);
    } while (n == -1 && errno == EINTR);
    return n;
}

/* Try one write per run. After a short write, send only the remaining bytes. */
static int write_all(int fd, const unsigned char *data, size_t size)
{
    while (size > 0) {
        ssize_t n = write(fd, data, size);
        if (n == -1 && errno == EINTR)
            continue;
        if (n == -1)
            return -1;
        if (n == 0) { /* No progress: avoid an infinite loop. */
            errno = EIO;
            return -1;
        }
        data += n;
        size -= (size_t)n;
    }
    return 0;
}

static int message(int fd, const char *s)
{
    return write_all(fd, (const unsigned char *)s, strlen(s));
}

/* Diagnostics use the same write loop. If stderr itself fails, return failure. */
static int error_text(const char *s)
{
    if (message(STDERR_FILENO, s) == -1)
        return -1;
    return -1;
}

static int system_error(const char *operation)
{
    int saved = errno;
    if (message(STDERR_FILENO, operation) == -1 ||
        message(STDERR_FILENO, ": ") == -1 ||
        message(STDERR_FILENO, strerror(saved)) == -1)
        return -1;
    return error_text("\n");
}

/* Reject partial numbers, leading whitespace, overflow and out-of-range sizes. */
static int parse_size(const char *text, size_t *size)
{
    char *end;
    errno = 0;
    long value = strtol(text, &end, 10);
    if (errno == ERANGE || end == text || *end != '\0' ||
        text[0] < '0' || text[0] > '9' || value < MIN_BUF || value > MAX_BUF)
        return error_text("Buffer size must be an integer from 64 to 1048576.\n");
    *size = (size_t)value;
    return 0;
}

static int prompt(const char *path)
{
    if (message(STDOUT_FILENO, "Destination file '") == -1 ||
        message(STDOUT_FILENO, path) == -1 ||
        message(STDOUT_FILENO, "' already exists. Copying will overwrite its contents.\n"
                "Do you want to continue? (y/n): ") == -1)
        return system_error("write prompt");
    return 0;
}

/* 1 = yes, 0 = no or EOF, -1 = error. Only accept a single letter plus Enter.
   Keep the line state across reads, even for very long invalid responses. */
static int confirm(const char *path)
{
    char input[128], choice = 0;
    int length = 0;
    if (prompt(path) == -1)
        return -1;
    for (;;) {
        ssize_t n = read_retry(STDIN_FILENO, input, sizeof input);
        if (n == -1)
            return system_error("read answer");
        if (n == 0)
            return 0;
        for (ssize_t i = 0; i < n; ++i) {
            if (input[i] != '\n') {
                if (length == 0)
                    choice = input[i];
                if (length < 2)
                    ++length;
                continue;
            }
            if (length == 1 && (choice == 'y' || choice == 'Y'))
                return 1;
            if (length == 1 && (choice == 'n' || choice == 'N'))
                return 0;
            length = 0;
            if (prompt(path) == -1)
                return -1;
        }
    }
}

static bool same_file(const struct stat *a, const struct stat *b)
{
    return a->st_dev == b->st_dev && a->st_ino == b->st_ino;
}

/* stat follows links. Comparing device and inode also catches hard links.
   Return 1 with an open destination, 0 for cancellation or -1 for failure. */
static int open_destination(const char *path, const struct stat *src, int *dst)
{
    struct stat before, now;
    /* O_WRONLY writes only. O_CREAT creates a missing file with private
       permissions. O_TRUNC clears previous contents before any holes are made. */
    int flags = O_WRONLY | O_CREAT | O_TRUNC;
    if (stat(path, &before) == -1) {
        if (errno != ENOENT)
            return system_error("stat destination");
        /* O_EXCL prevents silently overwriting a file created after stat. */
        flags |= O_EXCL;
    } else {
        if (same_file(src, &before))
            return error_text("Source and destination are the same file.\n");
        if (!S_ISREG(before.st_mode))
            return error_text("Destination must be a regular file.\n");
        int answer = confirm(path);
        if (answer <= 0)
            return answer;
        /* Detect replacement while the user was deciding. */
        if (stat(path, &now) == -1)
            return system_error("recheck destination");
        if (!same_file(&before, &now))
            return error_text("Destination changed during confirmation.\n");
    }
    *dst = open(path, flags, 0600);
    if (*dst == -1)
        return system_error("open destination");
    return 1;
}

/* The exercise treats ASCII '0' (0x30) AND binary zero (0x00) as holes.
   Reading a hole returns 0x00, so text digits are intentionally converted. */
static bool is_zero(unsigned char byte)
{
    return byte == '0' || byte == '\0';
}

static int copy_sparse(int src, int dst, unsigned char *buf, size_t size)
{
    off_t total_bytes_read = 0;
    for (;;) {
        ssize_t n = read_retry(src, buf, size);
        if (n == -1)
            return system_error("read source");
        if (n == 0)
            break;
        total_bytes_read += n;

        /* Partition only the bytes actually read into maximal runs.
           A run crossing a buffer boundary resumes in the next buffer. */
        size_t start = 0;
        while (start < (size_t)n) {
            bool hole = is_zero(buf[start]);
            size_t end = start + 1;
            while (end < (size_t)n && is_zero(buf[end]) == hole)
                ++end;
            size_t length = end - start;
            if (hole) {
                /* SEEK_CUR advances relative to the current file position.
                   The new position is returned on success, -1 on failure. */
                if (lseek(dst, (off_t)length, SEEK_CUR) == (off_t)-1)
                    return system_error("lseek destination");
            } else if (write_all(dst, buf + start, length) == -1) {
                return system_error("write destination");
            }
            start = end;
        }
    }
    /* Seeking alone never extends the file. This also handles all-zero input. */
    if (ftruncate(dst, total_bytes_read) == -1)
        return system_error("ftruncate destination");
    return 0;
}

int main(int argc, char **argv)
{
    size_t size = DEFAULT_BUF;
    if (argc != 3 && argc != 4) {
        error_text("Usage: ./sparse_copy <source_file> <destination_file> [buffer_size]\n");
        return 1;
    }
    if (argc == 4 && parse_size(argv[3], &size) == -1)
        return 1;

    int result = 1, dst = -1;
    unsigned char *buf = NULL;
    struct stat info;
    /* O_RDONLY protects the source from writes. O_NONBLOCK avoids blocking
       on a FIFO before fstat can reject it, and has no effect on regular files. */
    int src = open(argv[1], O_RDONLY | O_NONBLOCK);
    if (src == -1) {
        system_error("open source");
        return 1;
    }
    /* fstat inspects the actual open file, including its type and permissions. */
    if (fstat(src, &info) == -1) {
        system_error("fstat source");
        goto cleanup;
    }
    if (!S_ISREG(info.st_mode)) {
        error_text("Source must be a regular file.\n");
        goto cleanup;
    }
    buf = malloc(size);
    if (buf == NULL) {
        system_error("allocate buffer");
        goto cleanup;
    }
    int status = open_destination(argv[2], &info, &dst);
    if (status == -1)
        goto cleanup;
    if (status == 0) {
        if (message(STDOUT_FILENO, "Copy operation aborted by user.\n") == -1) {
            system_error("write cancellation");
            goto cleanup;
        }
        result = 0;
        goto cleanup;
    }
    if (copy_sparse(src, dst, buf, size) == -1)
        goto cleanup;

    /* Apply only the nine rwx bits after writing, independent of the umask. */
    if (fchmod(dst, info.st_mode & 0777) == -1) {
        system_error("fchmod destination");
        goto cleanup;
    }
    result = 0;

cleanup:
    free(buf);
    /* close can report delayed errors. Try both descriptors even if one fails. */
    if (dst != -1 && close(dst) == -1) {
        system_error("close destination");
        result = 1;
    }
    if (close(src) == -1) {
        system_error("close source");
        result = 1;
    }
    return result;
}
