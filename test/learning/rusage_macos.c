// Read macOS accounting for the training worker after exit, before reaping it.
#include <errno.h>
#include <libproc.h>
#include <spawn.h>
#include <stdio.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

int main(int argc, char **argv) {
    if (argc < 2) return 2;
    pid_t pid;
    int error = posix_spawn(&pid, argv[1], NULL, NULL, argv + 1, environ);
    if (error) {
        errno = error;
        perror("posix_spawn");
        return 1;
    }
    siginfo_t info = {0};
    int rc;
    do {
        rc = waitid(P_PID, pid, &info, WEXITED | WNOWAIT);
    } while (rc < 0 && errno == EINTR);
    struct rusage_info_v6 usage = {0};
    if (rc < 0 || proc_pid_rusage(pid, RUSAGE_INFO_V6, (rusage_info_t *)&usage) != 0) {
        perror("reading worker rusage");
        waitpid(pid, NULL, 0);
        return 1;
    }
    int status = 0;
    struct rusage ru = {0};
    do {
        rc = wait4(pid, &status, 0, &ru);
    } while (rc < 0 && errno == EINTR);
    if (rc != pid || !WIFEXITED(status) || WEXITSTATUS(status)) return 1;
    if (!usage.ri_energy_nj) {
        fprintf(stderr, "process energy counter unavailable\n");
        return 1;
    }
    fprintf(stderr, "%llu ri_energy_nj\n%llu peak memory footprint\n%ld maximum resident set size\n",
            usage.ri_energy_nj, usage.ri_lifetime_max_phys_footprint, ru.ru_maxrss);
    return 0;
}
