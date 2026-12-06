#include "kernel/types.h"
#include "user/user.h"

int
main(void)
{
  for (int i = 0; i < 3; i++) {
    int pid = fork();
    if (pid < 0) {
      printf("fork failed\n");
      exit(1);
    }
    if (pid == 0) {
      int start = uptime();
      while (uptime() - start < 30)   // busy loop for ~30 ticks
        ;
      printf("child %d (pid %d) done\n", i, getpid());
      exit(0);
    }
  }
  for (int i = 0; i < 3; i++)
    wait(0);
  exit(0);
}