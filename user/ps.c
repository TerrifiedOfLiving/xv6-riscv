#include "kernel/types.h"
#include "kernel/param.h"
#include "kernel/pinfo.h"
#include "user/user.h"


static char *states[] = {
  "UNUSED", "USED", "SLEEPING", "RUNNABLE", "RUNNING", "ZOMBIE"
};
#define NSTATES (sizeof(states) / sizeof(states[0]))

int
main(void)
{
  static struct pinfo list[NPROC];
  int n = getprocs(list, NPROC);

  if (n < 0) {
    fprintf(2, "ps: getprocs failed\n");
    exit(1);
  }
  
  printf("PID\tPPID\tSTATE\t   SIZE\tQUEUE\tWAIT\tBURST\tCONF\tNAME\n");
  for (int i = 0; i < n; i++) {
    char *st = (list[i].state >= 0 && list[i].state < NSTATES)
                   ? states[list[i].state]
                   : "???";
    printf("%d\t%d\t%s", list[i].pid, list[i].ppid, st);
    for (int k = strlen(st); k < 11; k++)
      printf(" ");
    printf("%d\t%d\t%d\t%d\t%d\t%s\n", (int)list[i].sz, list[i].queue,
           list[i].wait, list[i].burst, list[i].conf, list[i].name);
  }
  exit(0);
}