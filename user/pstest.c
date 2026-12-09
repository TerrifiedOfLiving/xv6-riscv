#include "kernel/types.h"
#include "user/user.h"
#include "kernel/pinfo.h"

int
main(void)
{
  int pids[3];

  for (int i = 0; i < 3; i++) {
    int pid = fork();
    if (pid < 0) {
      printf("fork failed\n");
      exit(1);
    }
    if (pid == 0) {
      if (i < 2)
        pause(1000);     // children 0,1: sleeping
      else
        for (;;) ;       // child 2: busy loop (RUNNING/RUNNABLE)
      exit(0);
    }
    pids[i] = pid;
  }

  pause(10);             // let the children start

  printf("parent pid = %d, children: %d %d %d\n",
         getpid(), pids[0], pids[1], pids[2]);

  int pid = fork();
  if (pid == 0) {
    char *argv[] = {"ps", 0};
    exec("ps", argv);
    printf("exec ps failed\n");
    exit(1);
  }
  wait(0);               // wait for ps

    // max smaller than number of processes
  static struct pinfo list[64];
  printf("getprocs max=2  -> %d\n", getprocs(list, 2));
  // max larger than number of processes
  printf("getprocs max=64 -> %d\n", getprocs(list, 64));
  // invalid argument
  printf("getprocs max=0  -> %d\n", getprocs(list, 0));
  for (int i = 0; i < 3; i++)
    kill(pids[i]);
  for (int i = 0; i < 3; i++)
    wait(0);

  exit(0);
}