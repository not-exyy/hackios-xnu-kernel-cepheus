/* SPDX-License-Identifier: MIT
 * Diagnostic CPU accounting. Keep per-core raw deltas: on this board the
 * small-core idle clock is not comparable with the fast-core accounting.
 */
#include <mach/mach.h>
#include <mach/processor_info.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <time.h>

static int sample(unsigned delay, unsigned interval, unsigned count)
{
    sleep(delay);
    for (unsigned n = 0; n < count; ++n) {
        processor_info_array_t a = NULL, b = NULL;
        natural_t ca = 0, cb = 0;
        mach_msg_type_number_t na = 0, nb = 0;
        if (host_processor_info(mach_host_self(), PROCESSOR_CPU_LOAD_INFO, &ca, &a, &na))
            return 1;
        const time_t began = time(NULL);
        sleep(interval);
        if (host_processor_info(mach_host_self(), PROCESSOR_CPU_LOAD_INFO, &cb, &b, &nb)) {
            vm_deallocate(mach_task_self(), (vm_address_t)a, na * sizeof(*a));
            return 1;
        }
        if (ca == cb && na == nb && na == ca * CPU_STATE_MAX) {
            for (natural_t c = 0; c < ca; ++c) {
                const unsigned *x = (unsigned *)a + c * CPU_STATE_MAX;
                const unsigned *y = (unsigned *)b + c * CPU_STATE_MAX;
                unsigned u = y[CPU_STATE_USER] - x[CPU_STATE_USER] + y[CPU_STATE_NICE] - x[CPU_STATE_NICE];
                unsigned s = y[CPU_STATE_SYSTEM] - x[CPU_STATE_SYSTEM];
                unsigned idle = y[CPU_STATE_IDLE] - x[CPU_STATE_IDLE];
                printf("CEPHEUS_CPU sample=%u epoch=%lld seconds=%u cpu=%u user_ticks=%u system_ticks=%u idle_ticks=%u\n",
                       n, (long long)began, interval, c, u, s, idle);
            }
            fflush(stdout);
        }
        vm_deallocate(mach_task_self(), (vm_address_t)a, na * sizeof(*a));
        vm_deallocate(mach_task_self(), (vm_address_t)b, nb * sizeof(*b));
    }
    return 0;
}
int main(int argc, char **argv)
{
    setbuf(stdout, NULL);
    if (argc != 4)
        return 2;
    unsigned delay = atoi(argv[1]), interval = atoi(argv[2]), count = atoi(argv[3]);
    if (delay > 300 || !interval || interval > 30 || !count || count > 30)
        return 2;
    return sample(delay, interval, count);
}
