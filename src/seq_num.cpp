#include <mpi.h>

#include <algorithm>
#include <map>
#include <unordered_set>
#include <vector>
#include <string.h>
#include <pthread.h>
#include <semaphore.h>
#include <time.h>

#include "dmtcp.h"
#include "dmtcp_assert.h"
#include "jconvert.h"
#include "kvdb.h"
#include "lower_half_ckpt.h"
#include "seq_num.h"
#include "mpi_nextfunc.h"
#include "virtual_id.h"

using dmtcp::kvdb::KVDBRequest;
using dmtcp::kvdb::KVDBResponse;

// #define DEBUG_SEQ_NUM

// A drain round is stalled if no process raised a target and the drain cannot
// end.  The drain hangs if, for this many stalled rounds in a row, no
// application thread runs outside MPI and no blocking MPI call returns.  Then
// each process that waits at a collective call gets a pass.
constexpr int HANG_ROUNDS = 2;
// After a stall this long in which no process ran below its targets, the
// waiting processes get a pass even if the drain does not hang: a process that
// has reached its targets may run for a long time without being part of the
// stall.
constexpr double STALL_PASS_SECONDS = 1.0;
// After n stalled rounds in a row, a round sleeps 2^n microseconds, but at
// most this long.  This bounds the requests to the coordinator in a long stall.
constexpr unsigned STALLED_ROUND_SLEEP_MAX_US = 5000;

// The bits of a process's state in a drain round.  The KVDB ORs them over the
// processes.
// The process is in a critical section: in a collective call.
constexpr int64_t STATE_IN_CRITICAL_SECTION = 1;
// An application thread runs outside MPI, and the process has reached its
// targets.
constexpr int64_t STATE_RUNNING = 2;
// An application thread runs outside MPI, and the process has not reached its
// targets.
constexpr int64_t STATE_RUNNING_BEHIND = 4;
// A blocking MPI call returned since the previous round.
constexpr int64_t STATE_RETURNED = 8;

extern "C" int MPI_Iprobe_internal(int source, int tag, MPI_Comm comm,
                                   int *flag, MPI_Status *status);
extern "C" int MPI_Test_internal(MPI_Request *request, int *flag,
                                 MPI_Status *status, bool isRealRequest);

extern int g_world_rank;
extern int g_world_size;
// Global communicator for MANA internal use
MPI_Comm g_world_comm;
volatile bool ckpt_pending;
int converged;
volatile phase_t current_phase = IS_READY;
int num_converged;
pthread_mutex_t seq_num_lock;
// The clocks of this process, by gid.  The descriptor of a communicator
// points to its clock.
static std::unordered_map<uint64_t, comm_clock> clocks;
// The gids of the clocks whose targets this process raised in the current
// drain.  The next drain round uploads their sequence numbers.
static std::vector<uint64_t> raised_clocks;
// True if this process added a clock in the current drain, after the drain
// shared the sequence numbers.
static bool added_clock;
// Counts the downloads of targets.  A process that waits for a drain checks its
// targets again only after one.
static unsigned long targets_version;
// True while this process holds a pass.  A pass lets the process start one
// collective call after it has reached all its targets.
static bool has_pass;
// The number of application threads in wait_while_targets_reached().
static int threads_waiting;
// The number of application threads in a blocking point-to-point call,
// MPI_Wait, MPI_Waitany, MPI_Probe or MPI_Finalize (begin_wait_in_mpi()).
static int threads_waiting_in_mpi;
// Counts the returns from those calls and from collective calls.
static unsigned long mpi_wait_returns;
// True once an application thread of this process has begun MPI_Finalize.
static bool finalize_begun;

// A communicator that this process freed.  Its real free waits for its
// MPI_Comm_free barrier: an MPI_Ibarrier that each member starts on the
// communicator in MPI_Comm_free.
struct pending_free {
  uint64_t gid;
  MPI_Comm real_comm;
  MPI_Request request;
};
static std::vector<pending_free> pending_frees;

void seq_num_init() {
  ckpt_pending = false;
  pthread_mutex_init(&seq_num_lock, NULL);
}

void seq_num_destroy() {
  pthread_mutex_destroy(&seq_num_lock);
}

void seq_num_reset() {
  ckpt_pending = false;
}

void print_seq_nums() {
  for (auto &pair : clocks) {
    printf("%d, %lu, %lu\n", g_world_rank, pair.first, pair.second.seq);
  }
  fflush(stdout);
}

int check_seq_nums() {
  int target_reached = 1;
  for (auto &pair : clocks) {
    if (pair.second.target > pair.second.seq) {
      target_reached = 0;
      break;
    }
  }
  return target_reached;
}

comm_clock*
add_comm_clock(uint64_t gid)
{
  pthread_mutex_lock(&seq_num_lock);
  auto inserted = clocks.emplace(gid, comm_clock{0, 0});
  ASSERT(inserted.second, "Two communicators have the gid {}", gid);
  comm_clock *clock = &inserted.first->second;
  if (ckpt_pending) {
    added_clock = true;
  }
  pthread_mutex_unlock(&seq_num_lock);
  return clock;
}

// Lets the MPI library make progress while this process waits for a drain.
// The other members may wait for a non-blocking collective that this process
// started.  The MPI library progresses that collective only during MPI calls.
static void
progress_mpi()
{
  MPI_Status status;
  int flag;
  MPI_Iprobe_internal(MPI_ANY_SOURCE, MPI_ANY_TAG, g_world_comm, &flag,
                      &status);
}

// Waits while a drain runs, this process has reached all its targets, and it
// holds no pass.  Call it under seq_num_lock.  Only a download of targets, a
// pass, or the end of the checkpoint can end the wait.  So it checks again
// only after one of them, and spins without the lock until then.
static void
wait_while_targets_reached()
{
  threads_waiting++;
  while (ckpt_pending && check_seq_nums() && !has_pass) {
    unsigned long version = targets_version;
    pthread_mutex_unlock(&seq_num_lock);
    do {
      progress_mpi();
    } while (ckpt_pending &&
             __atomic_load_n(&targets_version, __ATOMIC_RELAXED) == version &&
             !__atomic_load_n(&has_pass, __ATOMIC_RELAXED));
    pthread_mutex_lock(&seq_num_lock);
  }
  threads_waiting--;
}

void
begin_critical_section(MPI_Comm comm, bool counted)
{
  // NULL if 'counted' is false, or for an invalid handle, which the MPI call
  // then reports.
  mana_comm_desc *desc = counted ? get_comm_desc(comm) : NULL;
  // Checking ckpt_pending and incrementing the sequence number should be
  // atomic.  drain_mpi_collective() sets ckpt_pending and shares the
  // sequence numbers under this lock.
  pthread_mutex_lock(&seq_num_lock);
  wait_while_targets_reached();
  // The call uses up the pass, if any.
  __atomic_store_n(&has_pass, false, __ATOMIC_RELAXED);
  current_phase = IN_CS;
  if (desc == NULL) {
    pthread_mutex_unlock(&seq_num_lock);
    return;
  }
  comm_clock *clock = desc->clock;
  clock->seq++;
  // This process passed its target.  The next drain round uploads the new
  // target for the other members.
  if (ckpt_pending && clock->seq > clock->target) {
    clock->target = clock->seq;
    if (desc->size > 1) {
      raised_clocks.push_back(desc->gid);
    }
  }
  pthread_mutex_unlock(&seq_num_lock);
}

void commit_begin(MPI_Comm comm) {
  if (comm == MPI_COMM_NULL) {
    return;
  }
  begin_critical_section(comm, true);
}

void commit_finish(MPI_Comm comm) {
  // Only the start of a collective call waits for a drain.  After the call,
  // the process may have to send a message that another process needs to
  // reach its targets.
  current_phase = IS_READY;
  __atomic_add_fetch(&mpi_wait_returns, 1, __ATOMIC_RELAXED);
  // Each collective call frees the communicators whose MPI_Comm_free barriers
  // completed, also on a process that frees no more communicators.
  if (!pending_frees.empty()) {
    LOWER_HALF_DISABLE_CKPT();
    test_comm_free_barriers();
    LOWER_HALF_ENABLE_CKPT();
  }
}

void
begin_wait_in_mpi()
{
  __atomic_add_fetch(&threads_waiting_in_mpi, 1, __ATOMIC_RELAXED);
}

void
end_wait_in_mpi()
{
  __atomic_sub_fetch(&threads_waiting_in_mpi, 1, __ATOMIC_RELAXED);
  __atomic_add_fetch(&mpi_wait_returns, 1, __ATOMIC_RELAXED);
}

void
begin_finalize()
{
  // drain_mpi_collective() sets ckpt_pending under this lock.  So no drain
  // starts between the last check and the entry.
  begin_wait_in_mpi();
  pthread_mutex_lock(&seq_num_lock);
  while (ckpt_pending) {
    pthread_mutex_unlock(&seq_num_lock);
    do {
      progress_mpi();
    } while (ckpt_pending);
    pthread_mutex_lock(&seq_num_lock);
  }
  end_wait_in_mpi();
  finalize_begun = true;
  // The lower half is open while no checkpoint is pending, so this entry does
  // not wait.
  LOWER_HALF_DISABLE_CKPT();
  pthread_mutex_unlock(&seq_num_lock);
}

// Uploads 'seq', the sequence number of the clock 'gid', to the KVDB 'db',
// which keeps the maximum of the uploads.
static void
upload_seq(const char *db, uint64_t gid, unsigned long seq)
{
  dmtcp::string comm_id_str(jalib::XToString(gid));
  ASSERT(dmtcp::kvdb::request64(KVDBRequest::MAX, db, comm_id_str,
                                (int64_t)seq) == KVDBResponse::SUCCESS,
         "db={} key={}", db, comm_id_str);
}

void
upload_seq_num(const char *db)
{
  for (auto &pair : clocks) {
    upload_seq(db, pair.first, pair.second.seq);
  }
}

// Sets the target of each clock to its value in the KVDB 'db'.  A clock keeps
// its target if the KVDB has no value for it.  That is so for a clock that no
// process had at the start of the drain and whose target no process raised.
void
download_targets(const char *db)
{
  int64_t max_seq = 0;
  for (auto &pair : clocks) {
    dmtcp::string comm_id_str(jalib::XToString(pair.first));
    KVDBResponse rc = dmtcp::kvdb::get64(db, comm_id_str, &max_seq);
    ASSERT(rc == KVDBResponse::SUCCESS || rc == KVDBResponse::KEY_NOT_FOUND,
           "db={} key={} rc={}", db, comm_id_str, rc);
    if (rc == KVDBResponse::SUCCESS) {
      pair.second.target = max_seq;
    }
  }
  __atomic_add_fetch(&targets_version, 1, __ATOMIC_RELAXED);
}

// The KVDB key of entry 'i' in the list of the gids that a drain round raised.
static void
raised_entry_key(char *buf, size_t size, const char *round_key, int64_t i)
{
  snprintf(buf, size, "%s-%lld", round_key, (long long)i);
}

// Uploads the sequence number of each clock in raised_clocks to the KVDB 'db'.
// It also adds the gids to the round's list in 'list_db', whose length is the
// value of 'round_key' in 'count_db'.  Then it empties raised_clocks.
static void
upload_raised_targets(const char *db, const char *list_db,
                      const char *count_db, const char *round_key)
{
  std::vector<uint64_t> gids;
  // raised_clocks has a clock once for each call that raised its target.
  std::unordered_set<uint64_t> uploaded;
  for (uint64_t gid : raised_clocks) {
    std::unordered_map<uint64_t, comm_clock>::iterator it = clocks.find(gid);
    if (it == clocks.end() || !uploaded.insert(gid).second) {
      continue;
    }
    upload_seq(db, gid, it->second.seq);
    gids.push_back(gid);
  }
  raised_clocks.clear();
  int64_t first = 0;
  ASSERT(dmtcp::kvdb::request64(KVDBRequest::INCRBY, count_db, round_key,
                                gids.size(), &first) == KVDBResponse::SUCCESS,
         "db={} key={}", count_db, round_key);
  for (size_t i = 0; i < gids.size(); i++) {
    char entry[64];
    raised_entry_key(entry, sizeof(entry), round_key, first + i);
    ASSERT(dmtcp::kvdb::set64(list_db, entry, (int64_t)gids[i]) ==
             KVDBResponse::SUCCESS,
           "db={} key={}", list_db, entry);
  }
}

// Downloads the targets of the clocks in the round's list of raised gids (see
// upload_raised_targets()), which has 'raised' entries.  If the list is not
// shorter than the clocks of this process, it downloads all targets.
static void
download_raised_targets(const char *db, const char *list_db,
                        const char *round_key, int64_t raised)
{
  if (raised >= (int64_t)clocks.size()) {
    download_targets(db);
    return;
  }
  std::unordered_set<uint64_t> downloaded;
  for (int64_t i = 0; i < raised; i++) {
    char entry[64];
    raised_entry_key(entry, sizeof(entry), round_key, i);
    int64_t gid = 0;
    ASSERT(dmtcp::kvdb::get64(list_db, entry, &gid) == KVDBResponse::SUCCESS,
           "db={} key={}", list_db, entry);
    std::unordered_map<uint64_t, comm_clock>::iterator it = clocks.find(gid);
    if (it == clocks.end() || !downloaded.insert(gid).second) {
      continue;
    }
    dmtcp::string comm_id_str(jalib::XToString((uint64_t)gid));
    int64_t max_seq = 0;
    ASSERT(dmtcp::kvdb::get64(db, comm_id_str, &max_seq) ==
             KVDBResponse::SUCCESS,
           "db={} key={}", db, comm_id_str);
    it->second.target = max_seq;
  }
  __atomic_add_fetch(&targets_version, 1, __ATOMIC_RELAXED);
}

int
start_comm_free_barrier(uint64_t gid, MPI_Comm real_comm)
{
  pending_free f = {gid, real_comm, lh_info->MANA_REQUEST_NULL};
  int retval;
  JUMP_TO_LOWER_HALF(lh_info->fsaddr);
  retval = NEXT_FUNC(Ibarrier)(real_comm, &f.request);
  RETURN_TO_UPPER_HALF();
  if (retval == MPI_SUCCESS) {
    pending_frees.push_back(f);
  }
  return retval;
}

// Tests the MPI_Comm_free barrier of 'f' once, or until it completes if
// 'wait'.  When it completes, every member started its MPI_Comm_free: this
// function then frees the real communicator, erases the clock and returns
// true.
static bool
finish_free(pending_free *f, bool wait)
{
  int flag = 0;
  int retval;
  JUMP_TO_LOWER_HALF(lh_info->fsaddr);
  do {
    retval = NEXT_FUNC(Test)(&f->request, &flag, MPI_STATUS_IGNORE);
  } while (retval == MPI_SUCCESS && wait && !flag);
  if (retval == MPI_SUCCESS && flag) {
    retval = NEXT_FUNC(Comm_free)(&f->real_comm);
  }
  RETURN_TO_UPPER_HALF();
  ASSERT(retval == MPI_SUCCESS,
         "Freeing a communicator after its barrier failed: gid={} rc={}",
         f->gid, retval);
  if (flag) {
    pthread_mutex_lock(&seq_num_lock);
    clocks.erase(f->gid);
    pthread_mutex_unlock(&seq_num_lock);
  }
  return flag;
}

void
test_comm_free_barriers()
{
  for (size_t i = 0; i < pending_frees.size();) {
    if (finish_free(&pending_frees[i], false)) {
      pending_frees.erase(pending_frees.begin() + i);
    } else {
      i++;
    }
  }
}

void
complete_comm_free_barriers()
{
  for (pending_free &f : pending_frees) {
    finish_free(&f, true);
  }
  pending_frees.clear();
}

// Writes the KVDB name "/plugin/MANA/<what>-<start>-<generation>" to buf:
// <start> is when the computation started, and <generation> is the
// checkpoint's.  The coordinator keeps its KVDB across checkpoints, and across
// computations, until a restart, so each checkpoint needs names of its own.
// Every rank has both values from the coordinator before
// DMTCP_EVENT_PRESUSPEND.  Fails if the name is longer than 63 characters,
// where DMTCP would truncate it.
void
ckpt_kvdb_name(char *buf, size_t size, const char *what)
{
  DmtcpUniqueProcessId id = dmtcp_get_computation_id();
  unsigned long long start = id._time;
  unsigned int generation = id._computation_generation;
  int n =
    snprintf(buf, size, "/plugin/MANA/%s-%llx-%u", what, start, generation);
  // DMTCP silently truncates a KVDB name at 63 characters (kvdbId).
  ASSERT(n > 0 && n < 64 && (size_t)n < size, "KVDB name too long: {}", buf);
}

// Shares the sequence numbers.  Returns the number of ranks that can take part
// in the checkpoint: a rank that has begun MPI_Finalize cannot.  A rank that
// has exited after MPI_Finalize is not counted either, since DMTCP's barrier
// waits only for the processes that remain.  'first' is an OUT parameter: it
// is true on the first rank counted.
static int64_t
share_seq_nums(bool *first)
{
  char db[64] = { 0 };
  char ranks_id[64] = { 0 };
  ckpt_kvdb_name(db, sizeof(db), "comm-seq-max");
  ckpt_kvdb_name(ranks_id, sizeof(ranks_id), "CKPT-RANKS");

  upload_seq_num(db);
  int64_t before = -1;
  if (!finalize_begun) {
    ASSERT(dmtcp::kvdb::request64(KVDBRequest::INCRBY, ranks_id, "ranks", 1,
                                  &before) == KVDBResponse::SUCCESS,
           "db={}", ranks_id);
  }
  *first = before == 0;
  dmtcp_global_barrier("MANA-SHARE-SEQ-NUM");
  download_targets(db);
  int64_t ranks = 0;
  KVDBResponse rc = dmtcp::kvdb::get64(ranks_id, "ranks", &ranks);
  ASSERT(rc == KVDBResponse::SUCCESS || rc == KVDBResponse::KEY_NOT_FOUND,
         "db={} rc={}", ranks_id, rc);
  return ranks;
}

// Runs the rounds of the drain until every process has reached its targets,
// no process is in a critical section, no process raised a target in the
// round, and no process holds a pass.
static void
run_drain_rounds()
{
  int round_num = 0;
  int64_t num_converged = 0;
  int64_t states = 0;
  int64_t raised = 0;
  char db[64] = { 0 };
  ckpt_kvdb_name(db, sizeof(db), "comm-seq-max");

  // The other members see a raised target only in the next round, so a chain
  // of raises takes one round for each raise.  Therefore, only a round without
  // a raise counts as stalled.
  int stalled_rounds = 0;
  // The stalled rounds in a row in which the drain hung.
  int hang_rounds = 0;
  // When the stall began, or when the last passes were given.
  double stall_start = 0;
  unsigned long last_returns =
    __atomic_load_n(&mpi_wait_returns, __ATOMIC_RELAXED);
  while (true) {
    char key[64] = { 0 };
    char barrier_id[64] = { 0 };
    char state_id[64] = { 0 };
    char converge_id[64] = { 0 };
    char raised_id[64] = { 0 };
    char list_id[64] = { 0 };

    ckpt_kvdb_name(state_id, sizeof(state_id), "STATE");
    ckpt_kvdb_name(converge_id, sizeof(converge_id), "CONVERGE");
    ckpt_kvdb_name(raised_id, sizeof(raised_id), "TARGETS-RAISED");
    ckpt_kvdb_name(list_id, sizeof(list_id), "RAISED-GIDS");
    snprintf(barrier_id, 63, "MANA-PRESUSPEND-%06d", round_num);
    snprintf(key, 63, "round-%06d", round_num);

    // An application thread can raise a target, add a clock or erase a clock
    // at the same time.  The other members may have shared a higher sequence
    // number for a clock that this process added after it shared its own.  An
    // application thread adds a clock only in a critical section.  So a round
    // that does not see the new clock sees the process in the critical
    // section.
    pthread_mutex_lock(&seq_num_lock);
    if (added_clock) {
      download_targets(db);
      added_clock = false;
    }
    upload_raised_targets(db, list_id, raised_id, key);
    int target_reached = check_seq_nums();
    // A process that holds a pass will start a collective call.  So it does
    // not count as converged, and the drain cannot end yet.
    int converged_here = target_reached && !has_pass;
    // An application thread waits at a collective call that this process may
    // not start.
    bool waits_for_pass = threads_waiting > 0 && converged_here;
    int cs = current_phase == IN_CS;
    // The application thread is in none of the places where it waits: a
    // critical section, a collective call that it may not start, or a
    // blocking MPI call.
    bool running =
      !cs && threads_waiting == 0 &&
      __atomic_load_n(&threads_waiting_in_mpi, __ATOMIC_RELAXED) == 0;
    pthread_mutex_unlock(&seq_num_lock);
    unsigned long returns =
      __atomic_load_n(&mpi_wait_returns, __ATOMIC_RELAXED);
    int64_t state = (cs ? STATE_IN_CRITICAL_SECTION : 0) |
                    (running && target_reached ? STATE_RUNNING : 0) |
                    (running && !target_reached ? STATE_RUNNING_BEHIND : 0) |
                    (returns != last_returns ? STATE_RETURNED : 0);
    last_returns = returns;

    ASSERT(dmtcp::kvdb::request64(KVDBRequest::INCRBY, converge_id, key,
                                  converged_here) == KVDBResponse::SUCCESS,
           "db={} key={}", converge_id, key);
    ASSERT(dmtcp::kvdb::request64(KVDBRequest::OR, state_id, key, state) ==
             KVDBResponse::SUCCESS,
           "db={} key={}", state_id, key);

    dmtcp_global_barrier(barrier_id);

    ASSERT(dmtcp::kvdb::get64(converge_id, key, &num_converged) ==
             KVDBResponse::SUCCESS,
           "db={} key={}", converge_id, key);
    ASSERT(dmtcp::kvdb::get64(state_id, key, &states) ==
             KVDBResponse::SUCCESS,
           "db={} key={}", state_id, key);
    ASSERT(dmtcp::kvdb::get64(raised_id, key, &raised) ==
             KVDBResponse::SUCCESS,
           "db={} key={}", raised_id, key);

    // A process that reached its targets in this round can pass a target only
    // after its targets rise or it gets a pass.  Both happen only below.  So
    // if no process raised a target, the drain ends.
    if (!(states & STATE_IN_CRITICAL_SECTION) &&
        num_converged == g_world_size && raised == 0) {
      return;
    }
    if (raised > 0) {
      pthread_mutex_lock(&seq_num_lock);
      download_raised_targets(db, list_id, key, raised);
      pthread_mutex_unlock(&seq_num_lock);
      stalled_rounds = 0;
      hang_rounds = 0;
    } else {
      struct timespec ts;
      clock_gettime(CLOCK_MONOTONIC, &ts);
      double now = ts.tv_sec + ts.tv_nsec * 1e-9;
      if (stalled_rounds == 0) {
        stall_start = now;
      }
      stalled_rounds++;
      // A stalled drain may wait for a process that is late.  However, it may
      // also wait for a message that a waiting process sends only after its
      // next collective call.  The drain then hangs: no application thread
      // can move.  Every process reads the same states, so all count the
      // same hang rounds.
      if (states & (STATE_RUNNING | STATE_RUNNING_BEHIND | STATE_RETURNED)) {
        hang_rounds = 0;
      } else {
        hang_rounds++;
      }
      // A process that runs below its targets is late.  The drain must wait
      // for it anyway.  A pass would not end the drain sooner, and the late
      // process might then have to run further, to a call that the pass let
      // another process start.  So the timeout counts only while no such
      // process runs.
      if (states & STATE_RUNNING_BEHIND) {
        stall_start = now;
      }
      // A pass lets a waiting process start its collective call.  The process
      // still waits as it did at the upload, since only a download or a pass
      // ends the wait.  The timeout follows the clock of each process, so the
      // processes may give their passes in different rounds.
      if (hang_rounds >= HANG_ROUNDS ||
          now - stall_start >= STALL_PASS_SECONDS) {
        if (waits_for_pass) {
          pthread_mutex_lock(&seq_num_lock);
          __atomic_store_n(&has_pass, true, __ATOMIC_RELAXED);
          pthread_mutex_unlock(&seq_num_lock);
        }
        hang_rounds = 0;
        stall_start = now;
      }
      usleep(std::min(STALLED_ROUND_SLEEP_MAX_US,
                      1u << std::min(stalled_rounds, 16)));
    }

    round_num++;
  }
}

bool
drain_mpi_collective()
{
  bool first;
  // Publish our seq_num to kvdb.
  pthread_mutex_lock(&seq_num_lock);
  ckpt_pending = true;
  raised_clocks.clear();
  added_clock = false;
  __atomic_store_n(&has_pass, false, __ATOMIC_RELAXED);
  int64_t ranks = share_seq_nums(&first);
  // A rank that has begun MPI_Finalize cannot take part in the checkpoint.
  // After the barrier of share_seq_nums(), no rank can begin it.  So all ranks
  // see the same count.
  bool all_ranks = ranks == g_world_size;
  if (!all_ranks) {
    ckpt_pending = false;
  }
  pthread_mutex_unlock(&seq_num_lock);

  if (!all_ranks) {
    if (first) {
      fprintf(stderr, "MANA: a rank has called MPI_Finalize or exited, so "
              "this checkpoint cannot be taken.  The job continues without "
              "it.\n");
    }
    return false;
  }
  run_drain_rounds();
  return true;
}

// Completes the pending non-blocking collectives with MPI_Test.  Call it
// after drain_mpi_collective(): all ranks have then initiated the same
// collectives and commit_begin() blocks new ones, so each request completes.
// Call it with the lower half closed, so that no application thread is in
// MPI or tests these requests meanwhile.  The request then maps to
// MPI_REQUEST_NULL, so the application's later MPI_Wait/MPI_Test on it
// returns at once.  A rank that finishes first may stop calling MPI: its
// request completes only after its own part is done.
void
complete_pending_nonblocking_collectives()
{
  for (MPI_Request request : pending_collective_requests()) {
    int flag = 0;
    MPI_Status status;
    while (!flag) {
      int rc = MPI_Test_internal(&request, &flag, &status, false);
      ASSERT(rc == MPI_SUCCESS,
             "MPI_Test failed on a pending non-blocking collective: rc={}", rc);
    }
    update_virt_id((mana_mpi_handle){.request = request},
                   (mana_mpi_handle){.request = lh_info->MANA_REQUEST_NULL});
  }
}

// Tests each pending non-blocking collective once, under the same conditions
// as complete_pending_nonblocking_collectives(), and returns how many are
// still pending.
int
test_pending_nonblocking_collectives()
{
  int pending = 0;
  for (MPI_Request request : pending_collective_requests()) {
    int flag = 0;
    MPI_Status status;
    int rc = MPI_Test_internal(&request, &flag, &status, false);
    ASSERT(rc == MPI_SUCCESS,
           "MPI_Test failed on a pending non-blocking collective: rc={}", rc);
    if (flag) {
      update_virt_id((mana_mpi_handle){.request = request},
                     (mana_mpi_handle){.request = lh_info->MANA_REQUEST_NULL});
    } else {
      pending++;
    }
  }
  return pending;
}
