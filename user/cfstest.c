#include "kernel/types.h"
#include "user/user.h"

#define NCHILD   3
#define DURATION 200   // ticks every child computes (~20 s)

int
main(void)
{
  int nice[NCHILD] = {0, 5, 10};
  long res[NCHILD];
  int fds[2];
  int deadline;

  if (pipe(fds) < 0) {
    printf("pipe failed\n");
    exit(1);
  }
  deadline = uptime() + DURATION;

  for (int i = 0; i < NCHILD; i++) {
    int pid = fork();
    if (pid < 0) {
      printf("fork failed\n");
      exit(1);
    }
    if (pid == 0) {
      long count = 0;
      long r[2];

      if (setnice(getpid(), nice[i]) < 0)
        exit(1);
      while (uptime() < deadline)
        count++;
      r[0] = i;
      r[1] = count;
      write(fds[1], r, sizeof(r));
      exit(0);
    }
  }

  for (int i = 0; i < NCHILD; i++) {
    long r[2];
    read(fds[0], r, sizeof(r));
    res[r[0]] = r[1];
  }
  for (int i = 0; i < NCHILD; i++)
    wait(0);

  for (int i = 0; i < NCHILD; i++)
    printf("nice %d: counter = %d\n", nice[i], (int)res[i]);
  if (res[1] > 0 && res[2] > 0) {
    printf("nice0/nice5  x100 = %d (weights: 305)\n",
           (int)(res[0] * 100 / res[1]));
    printf("nice5/nice10 x100 = %d (weights: 304)\n",
           (int)(res[1] * 100 / res[2]));
  }
  exit(0);
}