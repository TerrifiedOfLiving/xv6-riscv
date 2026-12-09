#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "riscv.h"
#include "spinlock.h"
#include "proc.h"
#include "defs.h"
#include "pinfo.h"

struct cpu cpus[NCPU];

struct proc proc[NPROC];

struct proc *initproc;

int nextpid = 1;
struct spinlock pid_lock;

extern void forkret(void);
static void freeproc(struct proc *p);

extern char trampoline[]; // trampoline.S

// helps ensure that wakeups of wait()ing
// parents are not lost. helps obey the
// memory model when using p->parent.
// must be acquired before any p->lock.

#if defined(SCHEDULER_MLFQ)
// protects rand_state (LCG used by the approximate SJF queue)
static struct spinlock rand_lock;
static uint64 rand_state = 1;
#endif
struct spinlock wait_lock;


// Smallest vruntime among RUNNABLE/RUNNING processes (0 if there are none).
// Read without p->lock on purpose: it is only a heuristic lower bound,
// and taking other processes' locks here could break the lock order
// (wakeup() already holds one p->lock).
uint64
cfs_vmin(void)
{
  struct proc *p;
  uint64 vm = 0;
  int found = 0;

  for (p = proc; p < &proc[NPROC]; p++) {
    if (p->state == RUNNABLE || p->state == RUNNING) {
      if (!found || p->vruntime < vm) {
        vm = p->vruntime;
        found = 1;
      }
    }
  }
  return vm;
}

// Allocate a page for each process's kernel stack.
// Map it high in memory, followed by an invalid
// guard page.
void
proc_mapstacks(pagetable_t kpgtbl)
{
  struct proc *p;

  for (p = proc; p < &proc[NPROC]; p++) {
    char *pa = kalloc();
    if (pa == 0)
      panic("kalloc");
    uint64 va = KSTACK((int)(p - proc));
    kvmmap(kpgtbl, va, (uint64)pa, PGSIZE, PTE_R | PTE_W);
  }
}

// initialize the proc table.
void
procinit(void)
{
  struct proc *p;

  initlock(&pid_lock, "nextpid");
  initlock(&wait_lock, "wait_lock");
  #if defined(SCHEDULER_MLFQ)
    initlock(&rand_lock, "rand");
  #endif
  for (p = proc; p < &proc[NPROC]; p++) {
    initlock(&p->lock, "proc");
    p->state = UNUSED;
    p->kstack = KSTACK((int)(p - proc));
  }
}

// Must be called with interrupts disabled,
// to prevent race with process being moved
// to a different CPU.
int
cpuid()
{
  int id = r_tp();
  return id;
}

// Return this CPU's cpu struct.
// Interrupts must be disabled.
struct cpu *
mycpu(void)
{
  int id = cpuid();
  struct cpu *c = &cpus[id];
  return c;
}

// Return the current struct proc *, or zero if none.
struct proc *
myproc(void)
{
  push_off();
  struct cpu *c = mycpu();
  struct proc *p = c->proc;
  pop_off();
  return p;
}

int
allocpid()
{
  int pid;

  acquire(&pid_lock);
  pid = nextpid;
  nextpid = nextpid + 1;
  release(&pid_lock);

  return pid;
}

// Look in the process table for an UNUSED proc.
// If found, initialize state required to run in the kernel,
// and return with p->lock held.
// If there are no free procs, or a memory allocation fails, return 0.
static struct proc *
allocproc(void)
{
  struct proc *p;

  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->state == UNUSED) {
      goto found;
    } else {
      release(&p->lock);
    }
  }
  return 0;

found:
  p->pid = allocpid();
  p->state = USED;

  p->queue = 3;            // new processes start in queue 3 (FCFS)
  p->qenter = ticks;
  p->wait = 0;
  p->qticks = 0;
  p->burst = 2;            // default Time Burst
  p->conf = 50;            // default Confidence
  p->nice = 0;
  p->weight = 1024;
  p->vruntime = 0;
  p->cfs_ran = 0;

  // Allocate a trapframe page.
  if ((p->trapframe = (struct trapframe *)kalloc()) == 0) {
    freeproc(p);
    release(&p->lock);
    return 0;
  }

  // An empty user page table.
  p->pagetable = proc_pagetable(p);
  if (p->pagetable == 0) {
    freeproc(p);
    release(&p->lock);
    return 0;
  }

  // Set up new context to start executing at forkret,
  // which returns to user space.
  memset(&p->context, 0, sizeof(p->context));
  p->context.ra = (uint64)forkret;
  p->context.sp = p->kstack + PGSIZE;

  return p;
}

// free a proc structure and the data hanging from it,
// including user pages.
// p->lock must be held.
static void
freeproc(struct proc *p)
{
  if (p->trapframe)
    kfree((void *)p->trapframe);
  p->trapframe = 0;
  if (p->pagetable)
    proc_freepagetable(p->pagetable, p->sz);
  p->pagetable = 0;
  p->sz = 0;
  p->pid = 0;
  p->name[0] = 0;
  p->chan = 0;
  p->killed = 0;
  p->xstate = 0;
  p->state = UNUSED;
}

// Create a user page table for a given process, with no user memory,
// but with trampoline and trapframe pages.
pagetable_t
proc_pagetable(struct proc *p)
{
  pagetable_t pagetable;

  // An empty page table.
  pagetable = uvmcreate();
  if (pagetable == 0)
    return 0;

  // map the trampoline code (for system call return)
  // at the highest user virtual address.
  // only the supervisor uses it, on the way
  // to/from user space, so not PTE_U.
  if (mappages(pagetable, TRAMPOLINE, PGSIZE, (uint64)trampoline,
               PTE_R | PTE_X) < 0) {
    uvmfree(pagetable, 0);
    return 0;
  }

  // map the trapframe page just below the trampoline page, for
  // trampoline.S.
  if (mappages(pagetable, TRAPFRAME, PGSIZE, (uint64)(p->trapframe),
               PTE_R | PTE_W) < 0) {
    uvmunmap(pagetable, TRAMPOLINE, 1, 0);
    uvmfree(pagetable, 0);
    return 0;
  }

  return pagetable;
}

// Free a process's page table, and free the
// physical memory it refers to.
void
proc_freepagetable(pagetable_t pagetable, uint64 sz)
{
  uvmunmap(pagetable, TRAMPOLINE, 1, 0);
  uvmunmap(pagetable, TRAPFRAME, 1, 0);
  uvmfree(pagetable, sz);
}

// Set up first user process.
void
userinit(void)
{
  struct proc *p;

  p = allocproc();
  initproc = p;

  p->cwd = namei("/");

  p->queue = 1;            // init starts in queue 1

  p->state = RUNNABLE;

  release(&p->lock);
}

// Grow or shrink user memory by n bytes.
// Return 0 on success, -1 on failure.
int
growproc(int n)
{
  uint64 sz;
  struct proc *p = myproc();

  sz = p->sz;
  if (n > 0) {
    if (sz + n > TRAPFRAME) {
      return -1;
    }
    if ((sz = uvmalloc(p->pagetable, sz, sz + n, PTE_W)) == 0) {
      return -1;
    }
  } else if (n < 0) {
    sz = uvmdealloc(p->pagetable, sz, sz + n);
  }
  p->sz = sz;
  return 0;
}

// Create a new process, copying the parent.
// Sets up child kernel stack to return as if from fork() system call.
int
kfork(void)
{
  int i, pid;
  struct proc *np;
  struct proc *p = myproc();

  // Allocate process.
  if ((np = allocproc()) == 0) {
    return -1;
  }

  // Copy user memory from parent to child.
  if (uvmcopy(p->pagetable, np->pagetable, p->sz) < 0) {
    freeproc(np);
    release(&np->lock);
    return -1;
  }
  np->sz = p->sz;

  // copy saved user registers.
  *(np->trapframe) = *(p->trapframe);

  // Cause fork to return 0 in the child.
  np->trapframe->a0 = 0;

  // increment reference counts on open file descriptors.
  for (i = 0; i < NOFILE; i++)
    if (p->ofile[i])
      np->ofile[i] = filedup(p->ofile[i]);
  np->cwd = idup(p->cwd);

  safestrcpy(np->name, p->name, sizeof(p->name));

  if (p == initproc)       // the shell is forked by init: queue 1
    np->queue = 1;

  pid = np->pid;

  release(&np->lock);

  acquire(&wait_lock);
  np->parent = p;
  release(&wait_lock);

  acquire(&np->lock);
#if defined(SCHEDULER_CFS)
  np->vruntime = cfs_vmin();   // new process: max(0, vruntime_min)
#endif
  np->state = RUNNABLE;
  release(&np->lock);

  return pid;
}

// Pass p's abandoned children to init.
// Caller must hold wait_lock.
void
reparent(struct proc *p)
{
  struct proc *pp;

  for (pp = proc; pp < &proc[NPROC]; pp++) {
    if (pp->parent == p) {
      pp->parent = initproc;
      wakeup(initproc);
    }
  }
}

// Exit the current process.  Does not return.
// An exited process remains in the zombie state
// until its parent calls wait().
void
kexit(int status)
{
  struct proc *p = myproc();

  if (p == initproc)
    panic("init exiting");

  // Close all open files.
  for (int fd = 0; fd < NOFILE; fd++) {
    if (p->ofile[fd]) {
      struct file *f = p->ofile[fd];
      fileclose(f);
      p->ofile[fd] = 0;
    }
  }

  begin_op();
  iput(p->cwd);
  end_op();
  p->cwd = 0;

  acquire(&wait_lock);

  // Give any children to init.
  reparent(p);

  // Parent might be sleeping in wait().
  wakeup(p->parent);

  acquire(&p->lock);

  p->xstate = status;
  p->state = ZOMBIE;

  release(&wait_lock);

  // Jump into the scheduler, never to return.
  sched();
  panic("zombie exit");
}

// Wait for a child process to exit and return its pid.
// Return -1 if this process has no children.
int
kwait(uint64 addr)
{
  struct proc *pp;
  int havekids, pid;
  struct proc *p = myproc();

  acquire(&wait_lock);

  for (;;) {
    // Scan through table looking for exited children.
    havekids = 0;
    for (pp = proc; pp < &proc[NPROC]; pp++) {
      if (pp->parent == p) {
        // make sure the child isn't still in exit() or swtch().
        acquire(&pp->lock);

        havekids = 1;
        if (pp->state == ZOMBIE) {
          // Found one.
          pid = pp->pid;
          if (addr != 0 &&
              copyout(p->pagetable, p->sz, addr, (char *)&pp->xstate,
                      sizeof(pp->xstate)) < 0) {
            release(&pp->lock);
            release(&wait_lock);
            return -1;
          }
          pp->parent = 0;
          freeproc(pp);
          release(&pp->lock);
          release(&wait_lock);
          return pid;
        }
        release(&pp->lock);
      }
    }

    // No point waiting if we don't have any children.
    if (!havekids || killed(p)) {
      release(&wait_lock);
      return -1;
    }

    // Wait for a child to exit.
    sleep_prepare(p); //DOC: wait-sleep
    release(&wait_lock);
    sleep();
    acquire(&wait_lock);
  }
}

// Per-CPU process scheduler.
// Each CPU calls scheduler() after setting itself up.
// Scheduler never returns.  It loops, doing:
//  - choose a process to run.
//  - swtch to start running that process.
//  - eventually that process transfers control
//    via swtch back to the scheduler.
#if defined(SCHEDULER_MLFQ)

#define NQUEUE 3

// proc[] index of the last process that ran from queue 1. Races between
// CPUs can only change which process goes next, never break correctness.
static int rr_last = -1;


// Linear congruential generator: x(n+1) = (a * x(n) + c) mod m
// with a = 1103515245, c = 12345, m = 2^31.
// c is odd (coprime to m), and a-1 is divisible by 4 (the only prime
// factor of m is 2), so by Hull-Dobell the period is the full m.
// The low bits of a power-of-two LCG are weak, so we use bits 16..
static int
rand100(void)
{
  uint64 x;

  acquire(&rand_lock);
  rand_state = (1103515245UL * rand_state + 12345UL) & 0x7fffffff;
  x = rand_state;
  release(&rand_lock);
  return (int)((x >> 16) % 100);
}

// Choose the next process to run. On success returns the process with
// its p->lock held and state RUNNABLE. Returns 0 if nothing was chosen;
// *retry is then 1 if the table changed under us (try again at once)
// and 0 if nothing is runnable.
static struct proc *
mlfq_pick(int *retry)
{
  struct proc *p;
  struct proc *cand[NPROC];
  int burst[NPROC], conf[NPROC];
  int n, minq = NQUEUE + 1;

  *retry = 0;

  // highest-priority queue that has a RUNNABLE process
  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->state == RUNNABLE && p->queue < minq)
      minq = p->queue;
    release(&p->lock);
  }
  if (minq > NQUEUE)
    return 0;

  if (minq == 1) {
    // Round Robin: continue after the last process that ran from queue 1
    for (int k = 1; k <= NPROC; k++) {
      int i = (rr_last + k) % NPROC;
      p = &proc[i];
      acquire(&p->lock);
      if (p->state == RUNNABLE && p->queue == 1) {
        rr_last = i;
        return p;
      }
      release(&p->lock);
    }
  } else if (minq == 2) {
    // approximate SJF: look at the candidates from the smallest Time
    // Burst up; each one is taken with probability conf/100, the last
    // one is taken regardless.
    n = 0;
    for (p = proc; p < &proc[NPROC]; p++) {
      acquire(&p->lock);
      if (p->state == RUNNABLE && p->queue == 2) {
        cand[n] = p;
        burst[n] = p->burst;
        conf[n] = p->conf;
        n++;
      }
      release(&p->lock);
    }
    while (n > 0) {
      int m = 0;
      for (int k = 1; k < n; k++)
        if (burst[k] < burst[m])
          m = k;
      if (n == 1 || rand100() <= conf[m]) {
        p = cand[m];
        acquire(&p->lock);
        if (p->state == RUNNABLE && p->queue == 2)
          return p;
        release(&p->lock);
        break;
      }
      cand[m] = cand[n - 1];     // drop m and look at the next one
      burst[m] = burst[n - 1];
      conf[m] = conf[n - 1];
      n--;
    }
  } else {
    // FCFS: the process that entered queue 3 first
    struct proc *best = 0;
    uint best_t = 0;
    for (p = proc; p < &proc[NPROC]; p++) {
      acquire(&p->lock);
      if (p->state == RUNNABLE && p->queue == 3 &&
          (best == 0 || p->qenter < best_t)) {
        best = p;
        best_t = p->qenter;
      }
      release(&p->lock);
    }
    if (best) {
      acquire(&best->lock);
      if (best->state == RUNNABLE && best->queue == 3)
        return best;
      release(&best->lock);
    }
  }

  *retry = 1;
  return 0;
}

#endif

#if defined(SCHEDULER_CFS)

// Sum of the weights of all RUNNABLE/RUNNING processes. Locks are taken
// one at a time, so call it with no lock held.
static uint64
cfs_total_weight(void)
{
  struct proc *p;
  uint64 total = 0;

  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->state == RUNNABLE || p->state == RUNNING)
      total += p->weight;
    release(&p->lock);
  }
  return total;
}

// RUNNABLE process with the smallest vruntime (lower pid on a tie).
// Returns it with p->lock held, or 0 if nothing is runnable.
static struct proc *
cfs_pick(void)
{
  struct proc *p, *best;
  uint64 best_vr = 0;
  int best_pid = 0;

  for (;;) {
    best = 0;
    for (p = proc; p < &proc[NPROC]; p++) {
      acquire(&p->lock);
      if (p->state == RUNNABLE &&
          (best == 0 || p->vruntime < best_vr ||
           (p->vruntime == best_vr && p->pid < best_pid))) {
        best = p;
        best_vr = p->vruntime;
        best_pid = p->pid;
      }
      release(&p->lock);
    }
    if (best == 0)
      return 0;
    acquire(&best->lock);
    if (best->state == RUNNABLE)   // another CPU may have taken it meanwhile
      return best;
    release(&best->lock);
  }
}

#endif

// Per-CPU process scheduler.
// Each CPU calls scheduler() after setting itself up.
// Scheduler never returns.
void
scheduler(void)
{
  struct proc *p;
  struct cpu *c = mycpu();

  c->proc = 0;
  for (;;) {
    // The most recent process to run may have had interrupts
    // turned off; enable them to avoid a deadlock if all
    // processes are waiting. Then turn them back off
    // to avoid a possible race between an interrupt
    // and wfi.
    intr_on();
    intr_off();

#if defined(SCHEDULER_MLFQ)
    int retry;

    p = mlfq_pick(&retry);
    if (p) {
      // p->lock is held, as in the original scheduler loop
      p->state = RUNNING;
      p->qticks = 0;
      p->wait = 0;
      c->proc = p;
      swtch(&c->context, &p->context);

      mycpu()->intena = 0;
      c->proc = 0;
      release(&p->lock);
    } else if (!retry) {
      asm volatile("wfi");
    }
#elif defined(SCHEDULER_CFS)
    p = cfs_pick();
    if (p) {
      // p->lock is held, as in the other schedulers
      p->state = RUNNING;
      p->cfs_ran = 0;
      c->proc = p;
      swtch(&c->context, &p->context);

      mycpu()->intena = 0;
      c->proc = 0;
      release(&p->lock);
    } else {
      asm volatile("wfi");
    }
#else
    int found = 0;
    for (p = proc; p < &proc[NPROC]; p++) {
      acquire(&p->lock);
      if (p->state == RUNNABLE) {
        p->qticks = 0;
        p->state = RUNNING;
        c->proc = p;
        swtch(&c->context, &p->context);

        mycpu()->intena = 0;
        c->proc = 0;
        found = 1;
      }
      release(&p->lock);
    }
    if (found == 0) {
      asm volatile("wfi");
    }
#endif
  }
}
// Switch to scheduler.  Must hold only p->lock
// and have changed proc->state. Saves and restores
// intena because intena is a property of this
// kernel thread, not this CPU. It should
// be proc->intena and proc->noff, but that would
// break in the few places where a lock is held but
// there's no process.
void
sched(void)
{
  int intena;
  struct proc *p = myproc();

  if (!holding(&p->lock))
    panic("sched p->lock");
  if (mycpu()->noff != 1)
    panic("sched locks");
  if (p->state == RUNNING)
    panic("sched RUNNING");
  if (intr_get())
    panic("sched interruptible");

  intena = mycpu()->intena;
  swtch(&p->context, &mycpu()->context);
  mycpu()->intena = intena;
}

// Give up the CPU for one scheduling round.
void
yield(void)
{
  struct proc *p = myproc();
  acquire(&p->lock);
  p->state = RUNNABLE;
  sched();
  release(&p->lock);
}

// A fork child's very first scheduling by scheduler()
// will swtch to forkret.
void
forkret(void)
{
  extern char userret[];
  static int first = 1;
  struct proc *p = myproc();

  // Still holding p->lock from scheduler.
  release(&p->lock);

  if (first) {
    first = 0;

    // File system initialization must be run in the context of a
    // regular process (e.g., because it calls sleep), and thus cannot
    // be run from main().
    fsinit(ROOTDEV);

    // We can invoke kexec() now that file system is initialized.
    // Put the return value (argc) of kexec into a0.
    p->trapframe->a0 = kexec("/init", (char *[]){"/init", 0});
    if (p->trapframe->a0 == -1) {
      panic("exec");
    }
  }

  // return to user space, mimicing usertrap()'s return.
  prepare_return();
  uint64 satp = MAKE_SATP(p->pagetable);
  uint64 trampoline_userret = TRAMPOLINE + (userret - trampoline);
  ((void (*)(uint64))trampoline_userret)(satp);
}

// Register current process as waiting for wakeups on chan.
void
sleep_prepare(void *chan)
{
  struct proc *p = myproc();

  acquire(&p->lock);
  if (chan == 0)
    panic("sleep_prepare: zero chan");
  p->chan = chan;
  release(&p->lock);
}

// Put the thread to sleep.  Assumes sleep_prepare() was called before.
// If the channel registered by sleep_prepare() has been woken up in
// the meantime, do not go to sleep, and instead return immediately.
void
sleep(void)
{
  struct proc *p = myproc();

  acquire(&p->lock);
  if (p->chan != 0) {
    p->state = SLEEPING;
    sched();
  }
  release(&p->lock);
}

// Wake up all processes sleeping on channel chan.
void
wakeup(void *chan)
{
  struct proc *p;

  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->chan == chan) {
      // If the process is waiting for wakeups on this channel,
      // signal that the wakeup happened by clearing p->chan.
      p->chan = 0;

      // If this waiting process has gotten so far as to actually
      // go to sleep, also set it back to RUNNING.
      if (p->state == SLEEPING) {

        p->state = RUNNABLE;


        #if defined(SCHEDULER_CFS)
        {
          uint64 vm = cfs_vmin();
          if (p->vruntime < vm)     // woken process: max(own, vruntime_min)
            p->vruntime = vm;
        }
        #endif

      }
    }
    release(&p->lock);
  }
}

// Kill the process with the given pid.
// The victim won't exit until it tries to return
// to user space (see usertrap() in trap.c).
int
kkill(int pid)
{
  struct proc *p;

  if (pid == 0)
    return -1;

  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->pid == pid) {
      p->killed = 1;
      if (p->state == SLEEPING) {
        // Wake process from sleep().
        p->state = RUNNABLE;
      }
      release(&p->lock);
      return 0;
    }
    release(&p->lock);
  }
  return -1;
}

void
setkilled(struct proc *p)
{
  acquire(&p->lock);
  p->killed = 1;
  release(&p->lock);
}

int
killed(struct proc *p)
{
  int k;

  acquire(&p->lock);
  k = p->killed;
  release(&p->lock);
  return k;
}

// Copy to either a user address, or kernel address,
// depending on usr_dst.
// Returns 0 on success, -1 on error.
int
either_copyout(int user_dst, uint64 dst, void *src, uint64 len)
{
  struct proc *p = myproc();
  if (user_dst) {
    return copyout(p->pagetable, p->sz, dst, src, len);
  } else {
    memmove((char *)dst, src, len);
    return 0;
  }
}

// Copy from either a user address, or kernel address,
// depending on usr_src.
// Returns 0 on success, -1 on error.
int
either_copyin(void *dst, int user_src, uint64 src, uint64 len)
{
  struct proc *p = myproc();
  if (user_src) {
    return copyin(p->pagetable, p->sz, dst, src, len);
  } else {
    memmove(dst, (char *)src, len);
    return 0;
  }
}

// Print a process listing to console.  For debugging.
// Runs when user types ^P on console.
// No lock to avoid wedging a stuck machine further.
void
procdump(void)
{
  static char *states[] = {
    // clang-format off
    [UNUSED]    = "unused",
    [USED]      = "used",
    [SLEEPING]  = "sleep ",
    [RUNNABLE]  = "runble",
    [RUNNING]   = "run   ",
    [ZOMBIE]    = "zombie"
    // clang-format on
  };
  struct proc *p;
  char *state;

  printk("\n");
  for (p = proc; p < &proc[NPROC]; p++) {
    if (p->state == UNUSED)
      continue;
    if (p->state >= 0 && p->state < NELEM(states) && states[p->state])
      state = states[p->state];
    else
      state = "???";
    printk("%d %s %s", p->pid, state, p->name);
    
    #if defined(SCHEDULER_CFS)
      printk(" vruntime=%d nice=%d", (int)p->vruntime, p->nice);
    #endif
    
    printk("\n");
  }
}

int
kgetprocs(uint64 buf, int max)
{
  struct proc *p;
  struct proc *me = myproc();
  struct pinfo info;
  int n = 0;

  for (p = proc; p < &proc[NPROC] && n < max; p++) {
    // lock order: wait_lock first, then p->lock (same as kwait)
    acquire(&wait_lock);
    acquire(&p->lock);
    if (p->state == UNUSED) {
      release(&p->lock);
      release(&wait_lock);
      continue;
    }
    info.pid = p->pid;
    info.ppid = p->parent ? p->parent->pid : 0; // init has no parent
    info.state = p->state;
    info.sz = p->sz;
    info.queue = p->queue;
    info.wait = p->wait;
    info.burst = p->burst;
    info.conf = p->conf;
    safestrcpy(info.name, p->name, sizeof(info.name));
    release(&p->lock);
    release(&wait_lock);

    // copyout may sleep, so no locks may be held here
    if (copyout(me->pagetable, me->sz,
                buf + (uint64)n * sizeof(info),
                (char *)&info, sizeof(info)) < 0)
      return -1;
    n++;
  }
  return n;
}
// Called from the timer interrupt (usertrap/kerneltrap) on the CPU that
// is running a process. Counts the ticks of the current quantum and
// yields the CPU when the quantum (QUANTUM_RR ticks) is over.
void
sched_tick(void)
{
  struct proc *p = myproc();
  int expired;
#if defined(SCHEDULER_CFS)
  uint64 total, slice;
#endif

  if (p == 0)       // interrupt arrived inside the scheduler loop
    return;

#if defined(SCHEDULER_CFS)
  total = cfs_total_weight();
  acquire(&p->lock);
  // vruntime += dt * 1024 / weight, scaled by CFS_SCALE (dt = 1 tick)
  p->vruntime += (uint64)CFS_SCALE * 1024 / p->weight;
  p->cfs_ran++;
  if (total < (uint64)p->weight)
    total = p->weight;
  slice = (uint64)CFS_PERIOD * p->weight / total;
  if (slice < CFS_MIN_GRAN)
    slice = CFS_MIN_GRAN;
  expired = (p->cfs_ran >= slice);
  release(&p->lock);
#else
  acquire(&p->lock);
  p->qticks++;
  expired = (p->qticks >= QUANTUM_RR);
#if defined(SCHEDULER_MLFQ)
  if (p->queue == 3)       // FCFS: the clock never preempts it
    expired = 0;
#endif
  release(&p->lock);
#endif

  if (expired)
    yield();
}

#if defined(SCHEDULER_MLFQ)
// Called once per clock tick from clockintr (CPU 0). The wait counter
// only grows while the process is RUNNABLE; it is zeroed when the
// process gets the CPU (in scheduler) or when it is promoted here.
void
age_procs(void)
{
  struct proc *p;

  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->state == RUNNABLE && p->queue > 1) {
      p->wait++;
      if (p->wait >= AGING_TICKS) {
        p->queue--;          // 3 -> 2, 2 -> 1
        p->qenter = ticks;   // new arrival time (matters for FCFS)
        p->wait = 0;
      }
    }
    release(&p->lock);
  }
}
#endif

// set Time Burst and Confidence of process pid. 0 on success, -1 on error.
int
ksetsjf(int pid, int burst, int conf)
{
  struct proc *p;

  if (burst <= 0 || conf < 0 || conf > 100)
    return -1;
  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->state != UNUSED && p->pid == pid) {
      p->burst = burst;
      p->conf = conf;
      release(&p->lock);
      return 0;
    }
    release(&p->lock);
  }
  return -1;
}

// Linux prio_to_weight[]; index = nice + 20 (nice in -20..19)
static const int nice_weight[40] = {
  88761, 71755, 56483, 46273, 36291,   // -20 .. -16
  29154, 23254, 18705, 14949, 11916,   // -15 .. -11
   9548,  7620,  6100,  4904,  3906,   // -10 .. -6
   3121,  2501,  1991,  1586,  1277,   //  -5 .. -1
   1024,   820,   655,   526,   423,   //   0 ..  4
    335,   272,   215,   172,   137,   //   5 ..  9
    110,    87,    70,    56,    45,   //  10 .. 14
     36,    29,    23,    18,    15,   //  15 .. 19
};

// set nice (and the weight derived from it) of process pid.
// 0 on success, -1 if pid or nice is invalid.
int
ksetnice(int pid, int nice)
{
  struct proc *p;

  if (nice < -20 || nice > 19)
    return -1;
  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->state != UNUSED && p->pid == pid) {
      p->nice = nice;
      p->weight = nice_weight[nice + 20];
      release(&p->lock);
      return 0;
    }
    release(&p->lock);
  }
  return -1;
}