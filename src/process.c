#if !defined(_WIN32)
#define _DEFAULT_SOURCE 1  /* mkdtemp, setenv under -std=c11 (Linux) */
#define _DARWIN_C_SOURCE 1 /* the same on macOS */
#define _XOPEN_SOURCE 700
#endif
#include "process.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "common.h"

#ifdef _WIN32

#include <windows.h>

/* Quote one argument following the rules the C runtime uses to split a
   command line (backslashes only matter before a quote). */
static void quote_arg(StrBuf *sb, const char *a) {
    if (*a && !strpbrk(a, " \t\n\v\"")) {
        sb_puts(sb, a);
        return;
    }
    sb_putc(sb, '"');
    for (const char *p = a;; p++) {
        int backslashes = 0;
        while (*p == '\\') {
            backslashes++;
            p++;
        }
        if (!*p) {
            for (int i = 0; i < backslashes * 2; i++) sb_putc(sb, '\\');
            break;
        }
        if (*p == '"') {
            for (int i = 0; i < backslashes * 2 + 1; i++) sb_putc(sb, '\\');
        } else {
            for (int i = 0; i < backslashes; i++) sb_putc(sb, '\\');
        }
        sb_putc(sb, *p);
    }
    sb_putc(sb, '"');
}

static HANDLE open_for_child(const char *path) {
    SECURITY_ATTRIBUTES sa = {sizeof sa, NULL, TRUE};
    return CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
}

/* A program named without a folder ("gcc") is looked up on PATH only.
   CreateProcess on its own would look in the current folder first, so a
   gcc.exe dropped into a project folder would run when you compile there. */
static char *find_on_path(const char *name) {
    if (strpbrk(name, "\\/:")) return NULL; /* a path already: used as given */
    char path[32767];
    DWORD n = GetEnvironmentVariableA("PATH", path, sizeof path);
    if (n == 0 || n >= sizeof path) return NULL;
    bool has_ext = strchr(name, '.') != NULL;
    for (char *dir = strtok(path, ";"); dir; dir = strtok(NULL, ";")) {
        if (!*dir) continue;
        for (int k = 0; k < 2; k++) {
            if (k == 1 && has_ext) break;
            StrBuf sb = {0};
            sb_printf(&sb, "%s%s%s%s", dir, dir[strlen(dir) - 1] == '\\' ? "" : "\\", name, k == 0 && !has_ext ? ".exe" : "");
            DWORD a = GetFileAttributesA(sb.data);
            if (a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY)) return sb.data;
            sb_free(&sb);
        }
    }
    return NULL;
}

int run_process(const char *const *argv, const char *stdout_path, const char *stderr_path) {
    char *exe = find_on_path(argv[0]);
    if (!exe && !strpbrk(argv[0], "\\/:")) return -1; /* not on PATH: not found (never the current folder) */
    StrBuf cmd = {0};
    for (int i = 0; argv[i]; i++) {
        if (i) sb_putc(&cmd, ' ');
        quote_arg(&cmd, i == 0 && exe ? exe : argv[i]);
    }

    STARTUPINFOA si;
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    HANDLE out = INVALID_HANDLE_VALUE, err = INVALID_HANDLE_VALUE;
    if (stdout_path || stderr_path) {
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
        si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
        si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
        if (stdout_path) si.hStdOutput = out = open_for_child(stdout_path);
        if (stderr_path && stdout_path && strcmp(stderr_path, stdout_path) == 0)
            si.hStdError = out; /* same file: share one handle (a second open would fail) */
        else if (stderr_path)
            si.hStdError = err = open_for_child(stderr_path);
    }

    PROCESS_INFORMATION pi;
    BOOL ok = CreateProcessA(exe, cmd.data, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi);
    sb_free(&cmd);
    free(exe);
    int code = -1;
    if (ok) {
        WaitForSingleObject(pi.hProcess, INFINITE);
        DWORD exit_code = 0;
        GetExitCodeProcess(pi.hProcess, &exit_code);
        code = (int)exit_code;
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
    }
    if (out != INVALID_HANDLE_VALUE) CloseHandle(out);
    if (err != INVALID_HANDLE_VALUE) CloseHandle(err);
    return code;
}

char *temp_path(const char *suffix) {
    static int counter;
    char dir[MAX_PATH + 1];
    DWORD n = GetTempPathA(sizeof dir, dir);
    if (n == 0 || n > MAX_PATH) strcpy(dir, ".\\");
    StrBuf sb = {0};
    sb_printf(&sb, "%smesser-%lu-%d%s", dir, (unsigned long)GetCurrentProcessId(), ++counter, suffix);
    return sb.data;
}

void set_env(const char *name, const char *value) { SetEnvironmentVariableA(name, value); }

#else /* POSIX */

#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>

int run_process(const char *const *argv, const char *stdout_path, const char *stderr_path) {
    fflush(stdout);
    fflush(stderr);
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        if (stdout_path) {
            int fd = open(stdout_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
            if (fd >= 0) dup2(fd, 1);
        }
        if (stderr_path) {
            int fd = open(stderr_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
            if (fd >= 0) dup2(fd, 2);
        }
        execvp(argv[0], (char *const *)argv);
        _exit(127);
    }
    int status;
    if (waitpid(pid, &status, 0) < 0) return -1;
    if (WIFEXITED(status)) {
        int code = WEXITSTATUS(status);
        return code == 127 ? -1 : code;
    }
    if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
    return -1;
}

/* Temporary files go into a folder only this user can open, made fresh for
   each run (mkdtemp): in a shared /tmp, predictable names could be
   pre-created as links to someone's files and overwritten. */
static char *private_dir;

static void remove_private_dir(void) {
    if (private_dir) rmdir(private_dir); /* empty by now: callers remove their files */
}

char *temp_path(const char *suffix) {
    static int counter;
    if (!private_dir) {
        const char *dir = getenv("TMPDIR");
        if (!dir || !*dir) dir = "/tmp";
        StrBuf sb = {0};
        sb_printf(&sb, "%s/messer-XXXXXX", dir);
        if (mkdtemp(sb.data)) {
            private_dir = sb.data;
            atexit(remove_private_dir);
        } else {
            sb_free(&sb);
            private_dir = ".";
        }
    }
    StrBuf sb = {0};
    sb_printf(&sb, "%s/%d%s", private_dir, ++counter, suffix);
    return sb.data;
}

void set_env(const char *name, const char *value) { setenv(name, value, 1); }

#endif
