# GDB batch: #668 E2 caller census at the terminate_err startup panic.
# Fires AFTER the fault (break panic), so the measured path is unperturbed.
# Goal: name the supplier frame + locate the poisoned TCB in every table
# (all-tasks scan, zombie chain, deferred-kill slots, daemon cells,
# supervisor pid/slots). Best-effort on missing symbols: GDB prints the
# lookup error and continues — a partial census still convicts F2/F7/F9/F10.
set pagination off
set confirm off
set height 0
set width 0
set remotetimeout 30

target remote :1234

break panic
commands
  silent
  printf "\n========== 668 PANIC CAPTURED ==========\n"
  printf "msg: %s\n", $arg0
  printf "--- (b) backtrace: supplier frame hands poisoned TCB to terminate_err ---\n"
  bt 28
  set $ct = kernel::Scheduler::current_task()
  printf "--- current: %p id=%lu magic=0x%lx state=%d ---\n", $ct, ($ct?(uint64_t)$ct->id:0u), ($ct?(uint64_t)$ct->magic:0u), ($ct?(int)$ct->state:0)
  printf "--- (d) all-tasks scan: flag any magic != 0x5443424D41474943 ---\n"
  set $n = 0
  while $n < 64
    set $t = kernel::Scheduler::task_at($n)
    if $t != 0
      printf "  slot=%d id=%d magic=0x%lx st=%d gen=%u irqr=%d edfq=%d par=%lu\n", \
             $n, $t->id, (uint64_t)$t->magic, (int)$t->state, $t->generation, \
             $t->in_ready_queue_, $t->in_edf_queue_, $t->parent_id
      if (uint64_t)$t->magic != 0x5443424D41474943
        printf "    >>> POISONED/FREED TCB at slot %d addr=%p\n", $n, $t
      end
    end
    set $n = $n + 1
  end
  printf "--- (e) zombie chain walk (bound: count+8, stops at poisoned link) ---\n"
  printf "  head=%p tail=%p count=%lu\n", kernel::Scheduler::zombie_head_, kernel::Scheduler::zombie_tail_, (uint64_t)kernel::Scheduler::zombie_count_
  set $z = kernel::Scheduler::zombie_head_
  set $zi = 0
  while $z != 0
    if $zi > (int)(uint64_t)kernel::Scheduler::zombie_count_ + 8
      printf "  ... chain exceeds count+8, stopping\n"
      set $z = 0
    else
      printf "  z[%d]=%p id=%d magic=0x%lx st=%d gen=%u\n", $zi, $z, $z->id, (uint64_t)$z->magic, (int)$z->state, $z->generation
      if (uint64_t)$z->magic != 0x5443424D41474943
        printf "  >>> poisoned block reachable from zombie chain at z[%d]\n", $zi
        set $z = 0
      else
        set $z = $z->zombie_next_
        set $zi = $zi + 1
      end
    end
  end
  printf "--- (f) deferred-kill slots (16) ---\n"
  printf "  count=%lu\n", (uint64_t)kernel::sched_lifecycle::s_deferred_kill_count
  set $di = 0
  while $di < 16
    set $dk = kernel::sched_lifecycle::s_deferred_kill_tasks[$di]
    if $dk != 0
      printf "  slot=%d task=%p id=%d magic=0x%lx st=%d gen=%u wantgen=%u\n", $di, $dk, $dk->id, (uint64_t)$dk->magic, (int)$dk->state, $dk->generation, kernel::sched_lifecycle::s_deferred_kill_gens[$di]
      if (uint64_t)$dk->magic != 0x5443424D41474943
        printf "  >>> poisoned block in deferred-kill slot %d\n", $di
      end
    end
    set $di = $di + 1
  end
  printf "--- (g) daemon cells (get_entry OOB-safe: sentinel past MAX) ---\n"
  set $gi = 0
  while $gi < 16
    set $e = kernel::daemon::get_entry($gi)
    printf "  cell=%d name=%s pid=%lu\n", $gi, $e.name, $e.pid
    if $e.pid != 0
      set $dt = kernel::Scheduler::find_task($e.pid)
      if $dt == 0
        printf "  >>> cell %d pid %lu resolves to NULL\n", $gi, $e.pid
      else
        printf "    -> task=%p magic=0x%lx st=%d gen=%u\n", $dt, (uint64_t)$dt->magic, (int)$dt->state, $dt->generation
      end
    end
    set $gi = $gi + 1
  end
  printf "--- (h) supervisor pid + sdf slots ---\n"
  printf "  g_sup_pid=%lu\n", (uint64_t)kernel::supervisor::g_sup_pid
  set $st = kernel::Scheduler::find_task((uint64_t)kernel::supervisor::g_sup_pid)
  printf "  sup task=%p\n", $st
  set $si = 0
  while $si < 8
    printf "  sdf[%d].pid=%lu\n", $si, (uint64_t)kernel::supervisor::g_slots[$si].pid
    set $si = $si + 1
  end
  printf "--- (i/k) lock + switch state ---\n"
  printf "  scheduler_lock_depth_own=%d held=%d\n", (int)kernel::scheduler_lock_depth_own(), (int)kernel::Scheduler::scheduler_lock_held()
  info variables ^g_held
  info variables ^scheduler_load
  printf "--- end 668 census ---\n"
  shell echo "668_CAPTURED" > build/gdb-668-captured
  quit
end

continue
