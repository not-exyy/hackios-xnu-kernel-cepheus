/* This Mi 9 only. Four RX2 starts agreed within a second on epoch minus PM8150.
 * Move only the in-memory calendar forward, never write the PMIC or Android. */
#include "mini.h"
int main(int argc, char **argv, char **envp)
{
    (void)argc; (void)argv; (void)envp;
    uint64_t count=0;
    size_t size=sizeof(count);
    struct timeval now={0,0};
    if(sysctlbyname("hw.rtc_seconds",&count,&size,NULL,0) || size!=sizeof(count)
       || count<5874254 || count>321234254 || gettimeofday(&now,NULL)) {
        printf("resident-clock: no valid RTC calibration\n");
        return 1;
    }
    struct timeval rtc={(long)count+1792606875L,0};
    if(rtc.tv_sec>now.tv_sec && settimeofday(&rtc,NULL)) {
        printf("resident-clock: calendar update failed\n");
        return 1;
    }
    printf("resident-clock: PM8150 count=%ld epoch=%ld prior=%ld\n",(long)count,rtc.tv_sec,now.tv_sec);
    return 0;
}
