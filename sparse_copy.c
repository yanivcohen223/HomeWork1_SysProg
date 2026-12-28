// sparse_copy.c - copies a file and turns runs of zeros into holes.
// Uses Linux system calls only; stdio.h is not used anywhere.

// Expose the POSIX functions (ftruncate, fchmod, ...) under -std=c17.
#define _POSIX_C_SOURCE 200809L

#include <errno.h>     // errno, EINTR
#include <fcntl.h>     // open(), O_RDONLY, O_WRONLY, O_CREAT, O_TRUNC
#include <stdlib.h>    // strtol(), malloc(), free()
#include <string.h>    // strlen(), strerror()
#include <sys/stat.h>  // stat(), fstat(), fchmod(), S_ISREG()
#include <unistd.h>    // read(), write(), lseek(), ftruncate(), close()

#define DEFAULT_BUFFER_SIZE 4096L     // 4 KiB: one EXT4 logical block
#define MIN_BUFFER_SIZE     64L
#define MAX_BUFFER_SIZE     1048576L  // 1 MiB

// Writes exactly len bytes from buf to fd.
// write() may write fewer bytes than requested (partial write), so we loop
// and continue from the first byte that was not written yet.
// Returns 0 on success, or -1 on error (errno is set by write()).
static int write_all(int fd, const char *buf, size_t len)
{
    size_t written = 0;

    while (written < len) {
        ssize_t n = write(fd, buf + written, len - written);

        if (n == -1) {
            if (errno == EINTR) {
                continue;  // interrupted by a signal: try again
            }
            return -1;     // a real error
        }
        written += (size_t)n;
    }
    return 0;
}

// Prints "sparse_copy: <subject>: <reason>" to standard error.
// After a failed system call, reason is strerror(errno).
// The result of write_all() is ignored on purpose: if standard error itself
// is broken, there is nowhere left to report it.
static void print_error(const char *subject, const char *reason)
{
    (void)write_all(STDERR_FILENO, "sparse_copy: ", strlen("sparse_copy: "));
    (void)write_all(STDERR_FILENO, subject, strlen(subject));
    (void)write_all(STDERR_FILENO, ": ", strlen(": "));
    (void)write_all(STDERR_FILENO, reason, strlen(reason));
    (void)write_all(STDERR_FILENO, "\n", strlen("\n"));
}

// Converts text to a buffer size and checks that it is in the legal range.
// Returns 0 and stores the value in *size, or -1 if the text is not valid.
static int parse_buffer_size(const char *text, size_t *size)
{
    char *end = NULL;
    long value;

    errno = 0;  // strtol() reports overflow only through errno
    value = strtol(text, &end, 10);

    if (end == text || *end != '\0') {
        return -1;  // no digits at all, or extra characters after them
    }
    if (errno == ERANGE || value < MIN_BUFFER_SIZE || value > MAX_BUFFER_SIZE) {
        return -1;  // outside the range of long, or outside 64..1048576
    }

    *size = (size_t)value;
    return 0;
}

// Opens the source file for reading and checks that it is a regular file.
// O_RDONLY: we only read from the source.
// O_NONBLOCK: no effect on regular files, but without it open() would hang
// forever on a FIFO before we get the chance to reject it.
// Returns the file descriptor and fills *st, or returns -1 on error.
static int open_source(const char *path, struct stat *st)
{
    int fd = open(path, O_RDONLY | O_NONBLOCK);

    if (fd == -1) {
        print_error(path, strerror(errno));
        return -1;
    }
    if (fstat(fd, st) == -1) {
        print_error(path, strerror(errno));
        (void)close(fd);
        return -1;
    }
    if (!S_ISREG(st->st_mode)) {
        print_error(path, "not a regular file");
        (void)close(fd);
        return -1;
    }
    return fd;
}

// Asks the user whether to overwrite path, until the answer is valid.
// Returns 1 for y/Y, 0 for n/N or end of input, or -1 on error.
static int confirm_overwrite(const char *path)
{
    const char *before = "Destination file '";
    const char *after = "' already exists. Copying will overwrite its contents.\n"
                        "Do you want to continue? (y/n): ";

    for (;;) {
        char first = '\0';
        size_t length = 0;

        if (write_all(STDOUT_FILENO, before, strlen(before)) == -1 ||
            write_all(STDOUT_FILENO, path, strlen(path)) == -1 ||
            write_all(STDOUT_FILENO, after, strlen(after)) == -1) {
            return -1;
        }

        // Read one full line. Only its first character and length matter.
        for (;;) {
            char c;
            ssize_t n = read(STDIN_FILENO, &c, 1);

            if (n == -1) {
                if (errno == EINTR) {
                    continue;
                }
                return -1;
            }
            if (n == 0) {
                return 0;  // end of input: no approval, so do not overwrite
            }
            if (c == '\n') {
                break;
            }
            if (length == 0) {
                first = c;
            }
            length++;
        }

        if (length == 1 && (first == 'y' || first == 'Y')) {
            return 1;
        }
        if (length == 1 && (first == 'n' || first == 'N')) {
            return 0;
        }
    }
}

// A sparse byte is the character '0' (0x30) or the NUL byte '\0' (0x00).
static int is_sparse_byte(char c)
{
    return c == '0' || c == '\0';
}

// A zero run that we are still counting. It is kept between reads, because a
// run can start at the end of one buffer and continue in the next one.
struct zero_run {
    off_t length;  // how many sparse bytes were counted so far
    char byte;     // the last sparse byte, needed if the run has only one
};

// Handles a zero run after its last byte was found.
// Two or more sparse bytes are skipped with lseek() and become a hole.
// A single one is real data, like the '0' in "10", so it is written.
// Returns 0 on success, or -1 on error (errno is set).
static int end_zero_run(int dst_fd, struct zero_run *run)
{
    if (run->length == 1) {
        if (write_all(dst_fd, &run->byte, 1) == -1) {
            return -1;
        }
    } else if (run->length > 1) {
        // SEEK_CUR: move forward from the current position.
        if (lseek(dst_fd, run->length, SEEK_CUR) == -1) {
            return -1;
        }
    }
    run->length = 0;
    return 0;
}

// Splits the buffer into zero runs and data runs.
// Zero runs are only counted here, and end_zero_run() handles them.
// Each data run is written with one write_all() call.
// Returns 0 on success, or -1 on error (errno is set).
static int write_runs(int dst_fd, const char *buf, size_t len,
                      struct zero_run *run)
{
    size_t i = 0;

    while (i < len) {
        if (is_sparse_byte(buf[i])) {
            run->byte = buf[i];
            run->length++;
            i++;
            continue;
        }

        // A data byte: the zero run before it, if there was one, is over.
        if (end_zero_run(dst_fd, run) == -1) {
            return -1;
        }

        // Find the end of the data run. A single sparse byte with data right
        // after it stays inside the run.
        size_t start = i;

        while (i < len &&
               (!is_sparse_byte(buf[i]) ||
                (i + 1 < len && !is_sparse_byte(buf[i + 1])))) {
            i++;
        }
        if (write_all(dst_fd, buf + start, i - start) == -1) {
            return -1;
        }
    }
    return 0;
}

// Copies all the data, then sets the final size and permissions.
// Returns 0 on success, or -1 after printing an error.
static int copy_file(int src_fd, int dst_fd, char *buf, size_t buffer_size,
                     mode_t mode, const char *src_path, const char *dst_path)
{
    off_t total_bytes_read = 0;
    struct zero_run run = {0, '\0'};

    for (;;) {
        ssize_t n = read(src_fd, buf, buffer_size);

        if (n == -1) {
            if (errno == EINTR) {
                continue;  // interrupted by a signal: try again
            }
            print_error(src_path, strerror(errno));
            return -1;
        }
        if (n == 0) {
            break;  // end of file
        }
        total_bytes_read += n;

        // Only the n bytes that were really read are valid.
        if (write_runs(dst_fd, buf, (size_t)n, &run) == -1) {
            print_error(dst_path, strerror(errno));
            return -1;
        }
    }

    // The file may end in the middle of a zero run, so finish it here.
    if (end_zero_run(dst_fd, &run) == -1) {
        print_error(dst_path, strerror(errno));
        return -1;
    }

    // lseek() alone does not change the file size. If the source ends with
    // zeros, the destination is still too short, so set the exact size here.
    if (ftruncate(dst_fd, total_bytes_read) == -1) {
        print_error(dst_path, strerror(errno));
        return -1;
    }

    // Keep only the rwx bits of user, group and others (0777).
    if (fchmod(dst_fd, mode & 0777) == -1) {
        print_error(dst_path, strerror(errno));
        return -1;
    }
    return 0;
}

int main(int argc, char *argv[])
{
    const char *usage =
        "Usage: ./sparse_copy <source_file> <destination_file> [buffer_size]\n";
    size_t buffer_size = (size_t)DEFAULT_BUFFER_SIZE;
    struct stat src_stat;
    struct stat dst_stat;
    int src_fd;

    // argv[0] is the program name, so 2 or 3 arguments mean argc 3 or 4.
    if (argc != 3 && argc != 4) {
        (void)write_all(STDERR_FILENO, usage, strlen(usage));
        return 1;
    }

    if (argc == 4 && parse_buffer_size(argv[3], &buffer_size) == -1) {
        print_error(argv[3], "buffer size must be an integer from 64 to 1048576");
        return 1;
    }

    src_fd = open_source(argv[1], &src_stat);
    if (src_fd == -1) {
        return 1;  // open_source() already printed the error
    }

    if (stat(argv[2], &dst_stat) == 0) {
        // The same device and inode mean that both names are the same file.
        // Opening it with O_TRUNC would erase the source before we read it.
        if (src_stat.st_dev == dst_stat.st_dev &&
            src_stat.st_ino == dst_stat.st_ino) {
            print_error(argv[2], "source and destination are the same file");
            (void)close(src_fd);
            return 1;
        }
        if (!S_ISREG(dst_stat.st_mode)) {
            print_error(argv[2], "destination is not a regular file");
            (void)close(src_fd);
            return 1;
        }

        int answer = confirm_overwrite(argv[2]);

        if (answer == -1) {
            print_error("overwrite prompt", strerror(errno));
            (void)close(src_fd);
            return 1;
        }
        if (answer == 0) {
            const char *aborted = "Copy operation aborted by user.\n";

            if (write_all(STDOUT_FILENO, aborted, strlen(aborted)) == -1) {
                print_error("standard output", strerror(errno));
                (void)close(src_fd);
                return 1;
            }
            if (close(src_fd) == -1) {
                print_error(argv[1], strerror(errno));
                return 1;
            }
            return 0;
        }
    } else if (errno != ENOENT) {
        // ENOENT only means that the destination does not exist yet.
        print_error(argv[2], strerror(errno));
        (void)close(src_fd);
        return 1;
    }

    char *buf = malloc(buffer_size);

    if (buf == NULL) {
        print_error("malloc", strerror(errno));
        (void)close(src_fd);
        return 1;
    }

    // O_WRONLY: write only. O_CREAT: create the file if it does not exist.
    // O_TRUNC: erase the old contents. 0600: only the owner has access until
    // fchmod() sets the final permissions.
    int dst_fd = open(argv[2], O_WRONLY | O_CREAT | O_TRUNC, 0600);

    if (dst_fd == -1) {
        print_error(argv[2], strerror(errno));
        free(buf);
        (void)close(src_fd);
        return 1;
    }

    int exit_code = 0;

    if (copy_file(src_fd, dst_fd, buf, buffer_size, src_stat.st_mode,
                  argv[1], argv[2]) == -1) {
        exit_code = 1;
    }
    free(buf);

    // close() can report a delayed write error, so it is checked as well.
    if (close(src_fd) == -1) {
        print_error(argv[1], strerror(errno));
        exit_code = 1;
    }
    if (close(dst_fd) == -1) {
        print_error(argv[2], strerror(errno));
        exit_code = 1;
    }
    return exit_code;
}
