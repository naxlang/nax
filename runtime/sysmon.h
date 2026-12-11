#ifndef NAX_SYSMON_H
#define NAX_SYSMON_H

void wait_sysmond(void);
void sysmon_notify_runnable(void);
void sysmon_notify_stw(void);

#endif // NAX_SYSMON_H
