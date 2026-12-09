#include "kernel/types.h"
#include "kernel/param.h"
#include "kernel/pinfo.h"
#include "user/user.h"

static struct pinfo list[NPROC];
static char *states[] = {
  "UNUSED", "USED", "SLEEPING", "RUNNABLE", "RUNNING", "ZOMBIE"
};

static void
show(char *title)
{
  int n = getprocs(list, NPROC);

  printf("--- %s (tick %d) ---\n", title, uptime());
  printf("PID PPID STATE    QUEUE WAIT BURST CONF NAME\n");
  for (int i = 0; i < n; i++) {
    printf("%d   %d    %s  q%d    %d    %d     %d    %s\n",
           list[i].pid, list[i].ppid, states[list[i].state],
           list[i].queue, list[i].wait, list[i].burst, list[i].conf,
           list[i].name);
  }
}

int
main(void)
{
  int burst[2] = {2, 8};
  int conf[2] = {70, 50};
  int t0 = uptime();
  int deadline = t0 + AGING_TICKS + 20 + 300;   // common end time
  int fds[2];
    pipe(fds);

  for (int i = 0; i < 2; i++) {
    int pid = fork();
    if (pid < 0) {
      printf("fork failed\n");
      exit(1);
    }
    if (pid == 0) {
      uint64 count = 0;
      while (uptime() < deadline)
        count++;
      long r[2] = {i, (long)count};
      write(fds[1], r, sizeof(r));
      exit(0);
    }
    setsjf(pid, burst[i], conf[i]);
  }

  show("start");

  // FCFS never preempts us, so the children stay RUNNABLE and age
  while (uptime() < t0 + AGING_TICKS + 20)
    ;

  show("after aging");

    for (int i = 0; i < 2; i++) {
    long r[2];
    read(fds[0], r, sizeof(r));
    printf("child %d (burst=%d conf=%d): counter = %d\n",
           (int)r[0], burst[(int)r[0]], conf[(int)r[0]], (int)r[1]);
    }

  for (int i = 0; i < 2; i++)
    wait(0);
  printf("done\n");
  exit(0);
}