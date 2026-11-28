/* peakmem <stats file> <program> [args...]: runs the program (its output
   goes through), then writes "<wall ms> <peak working set KB>" to the stats
   file. The process handle stays open after it exits, so its memory counters
   can still be read. Windows only (bench/run.ps1 builds it). */
#include <windows.h>
#include <psapi.h>
#include <stdio.h>
#include <string.h>

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: peakmem <stats file> <program> [args...]\n");
        return 2;
    }
    static char cmd[32768];
    size_t n = 0;
    for (int i = 2; i < argc; i++) {
        int quote = strchr(argv[i], ' ') != NULL;
        n += (size_t)snprintf(cmd + n, sizeof cmd - n, "%s%s%s%s", i > 2 ? " " : "", quote ? "\"" : "", argv[i], quote ? "\"" : "");
    }
    STARTUPINFOA si = {sizeof si};
    PROCESS_INFORMATION pi;
    LARGE_INTEGER f, a, b;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&a);
    if (!CreateProcessA(NULL, cmd, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi)) {
        fprintf(stderr, "peakmem: can't start %s (error %lu)\n", argv[2], GetLastError());
        return 2;
    }
    WaitForSingleObject(pi.hProcess, INFINITE);
    QueryPerformanceCounter(&b);
    PROCESS_MEMORY_COUNTERS pmc = {sizeof pmc};
    GetProcessMemoryInfo(pi.hProcess, &pmc, sizeof pmc);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    FILE *s = fopen(argv[1], "w");
    if (s) {
        fprintf(s, "%.1f %zu\n", (double)(b.QuadPart - a.QuadPart) * 1000.0 / (double)f.QuadPart, pmc.PeakWorkingSetSize / 1024);
        fclose(s);
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return (int)code;
}
