#include <assert.h>
#include <stdio.h>

#ifndef _WIN32
#  include <signal.h>
#  include <sys/types.h>
#  include <sys/wait.h>
#  include <unistd.h>
#endif

#include "internal.h"

static int evaluations;

static int fail_with_side_effect(void) {
  evaluations++;
  return 0;
}

int main(void) {
  MIZU_ASSERT(1);
  (void) fail_with_side_effect;
#ifdef MIZU_DEBUG
#  ifndef _WIN32
  pid_t pid = fork();
  assert(pid >= 0);
  if (pid == 0) {
    MIZU_ASSERT(fail_with_side_effect());
    _Exit(0);
  }
  int status;
  assert(waitpid(pid, &status, 0) == pid);
  assert(WIFSIGNALED(status));
  assert(WTERMSIG(status) == SIGABRT);
  assert(evaluations == 0);
#  endif
#else
  MIZU_ASSERT(fail_with_side_effect());
  assert(evaluations == 0);
#endif
  puts("test_assert: ok");
  return 0;
}
