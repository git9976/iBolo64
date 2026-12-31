// SPDX-License-Identifier: GPL-3.0-or-later
//
// The persona operations follow iDroid's kernel/bsd_misc.cpp (GPL-3.0-or-later).

#include "ikernel/identity.h"
#include "xnu/identity.h"

#include <algorithm>
#include <cstring>
#include <vector>

#include "base/log.h"
#include "kernel/gen/trap_names.inc"
#include "vm/guest_space.h"
#include "xnu/proc.h"
#include "xnu/shm.h"
#include "xnu/trap.h"

namespace idw::ikernel::identity {
namespace {

using namespace idroid::gen;
namespace proc = idroid::proc;
namespace shm = idroid::shm;
namespace space = guest_space;
using files::Result;

constexpr int kEperm = 1, kEsrch = 3, kEfault = 14, kEinval = 22, kErange = 34, kEnotsup = 45;
constexpr uint32_t kKeep = 0xFFFFFFFF;

// Changes real, effective and saved ids as `ids` asks. Only root may take an id it does not have.
int change(uint32_t& real, uint32_t& effective, uint32_t& saved, const uint32_t (&ids)[3]) {
  auto& cred = proc::cred();
  for (const uint32_t id : ids)
    if (id != kKeep && cred.euid != 0 && id != real && id != effective && id != saved) return kEperm;
  if (ids[0] != kKeep) real = ids[0];
  if (ids[1] != kKeep) effective = ids[1];
  if (ids[2] != kKeep) saved = ids[2];
  cred.changed = true;
  return 0;
}
int change_user(uint32_t real, uint32_t effective, uint32_t saved) {
  auto& c = proc::cred();
  return change(c.ruid, c.euid, c.svuid, {real, effective, saved});
}
int change_group(uint32_t real, uint32_t effective, uint32_t saved) {
  auto& c = proc::cred();
  return change(c.rgid, c.egid, c.svgid, {real, effective, saved});
}

Result get_groups(uint64_t count, uint64_t to) {
  const auto& cred = proc::cred();
  const uint32_t n = std::max<uint32_t>(cred.ngroups, 1);
  if (!count) return {0, n};
  if (count < n) return {kEinval};
  const uint32_t only = cred.egid;
  return space::copy_out(to, cred.ngroups ? cred.groups : &only, n * 4) ? Result{0, n} : Result{kEfault};
}
int set_groups(uint64_t count, uint64_t from) {
  auto& cred = proc::cred();
  if (cred.euid) return kEperm;
  if (count > 16) return kEinval;
  uint32_t groups[16];
  if (count && !space::copy_in(groups, from, count * 4)) return kEfault;
  memcpy(cred.groups, groups, count * 4);
  cred.ngroups = static_cast<uint32_t>(count);
  if (count) cred.egid = groups[0];
  return 0;
}

// ---- personas ----

constexpr int kMaxPersonas = 64;
struct Persona {  // struct kpersona_info
  uint32_t version, id;
  int32_t type;
  uint8_t groups[76];
  char name[256];
  uint32_t uid;
};
static_assert(sizeof(Persona) == 348);
struct Personas {
  shm::Lock lock;
  int count;
  uint32_t next;
  Persona all[kMaxPersonas];
};
Personas* g_personas;

bool find_persona(uint32_t id, Persona* out) {
  shm::Hold hold(g_personas->lock);
  for (int i = 0; i < g_personas->count; ++i)
    if (g_personas->all[i].id == id) {
      *out = g_personas->all[i];
      return true;
    }
  return false;
}

// persona(operation, flags, info, ids, count, path)
Result persona(const uint64_t* a) {
  const uint32_t operation = static_cast<uint32_t>(a[0]);
  int32_t about = proc::self_pid();
  if ((operation == 6 || operation == 10) && a[3] && !space::copy_in(&about, a[3] + (operation == 10 ? 20 : 0), 4))
    return {kEfault};
  const uint32_t current = proc::persona_of_pid(about);
  Persona info;
  switch (operation) {
    case 1: case 2: {  // allocate
      if (!a[2]) return {kEinval};
      if (!space::copy_in(&info, a[2], sizeof info)) return {kEfault};
      {
        shm::Hold hold(g_personas->lock);
        if (g_personas->count == kMaxPersonas) return {kEinval};
        if (info.id == 0 || info.id == proc::kNoPersona) info.id = 1000 + g_personas->next++;
        g_personas->all[g_personas->count++] = info;
      }
      return {a[3] && !space::copy_out(a[3], &info.id, 4) ? kEfault : 0};
    }
    case 3: {  // free
      uint32_t id = 0;
      if (a[3] && !space::copy_in(&id, a[3], 4)) return {kEfault};
      shm::Hold hold(g_personas->lock);
      Persona* const end = g_personas->all + g_personas->count;
      Persona* const at = std::find_if(g_personas->all, end, [&](const Persona& p) { return p.id == id; });
      if (at == end) return {kEsrch};
      *at = *(end - 1);
      --g_personas->count;
      return {};
    }
    case 4: case 6: case 10:  // the caller's id; that of a process, by its id or audit token
      if (!find_persona(current, &info)) return {kEsrch};
      if (operation == 4) return {a[3] && !space::copy_out(a[3], &current, 4) ? kEfault : 0};
      return {a[2] && !space::copy_out(a[2], &info, sizeof info) ? kEfault : 0};
    case 5: {  // of an id, 0 for the caller's
      uint32_t id = 0;
      if (a[3] && !space::copy_in(&id, a[3], 4)) return {kEfault};
      if (!find_persona(id ? id : current, &info)) return {kEsrch};
      return {a[2] && !space::copy_out(a[2], &info, sizeof info) ? kEfault : 0};
    }
    case 7: case 9: {  // those of a name and an id, either may be left open; those of a type
      if (!a[2]) return {kEinval};
      if (!space::copy_in(&info, a[2], operation == 7 ? sizeof info : 12)) return {kEfault};
      const auto wanted = [&](const Persona& p) {
        if (operation == 9) return p.type == info.type;
        return (!info.name[0] || !strncmp(p.name, info.name, sizeof p.name)) && (info.id == proc::kNoPersona || p.id == info.id);
      };
      uint64_t room = 0;
      if (a[4] && !space::copy_in(&room, a[4], sizeof room)) return {kEfault};
      std::vector<uint32_t> ids;
      {
        shm::Hold hold(g_personas->lock);
        for (int i = 0; i < g_personas->count; ++i)
          if (wanted(g_personas->all[i])) ids.push_back(g_personas->all[i].id);
      }
      const uint64_t found = ids.size(), n = std::min(found, room);
      if (a[3] && n && !space::copy_out(a[3], ids.data(), n * 4)) return {kEfault};
      return {a[4] && !space::copy_out(a[4], &found, sizeof found) ? kEfault : 0};
    }
    default:
      logf("ikernel: missing persona operation %u", operation);
      return {kEnotsup};
  }
}

int32_t pid_or_self(uint64_t pid) { return static_cast<int32_t>(pid) ? static_cast<int32_t>(pid) : proc::self_pid(); }

}  // namespace

void init() { shm::root(g_personas); }

bool call(int number, const uint64_t* a, Result* result) {
  const uint32_t w0 = static_cast<uint32_t>(a[0]), w1 = static_cast<uint32_t>(a[1]);
  auto& cred = proc::cred();
  auto done = [&](Result r) {
    *result = r;
    return true;
  };
  switch (number) {
    // Some of these give two values: real and effective id, own and parent process id.
    case B_getuid: return done({0, cred.ruid, cred.euid});
    case B_geteuid: return done({0, cred.euid});
    case B_getgid: return done({0, cred.rgid, cred.egid});
    case B_getegid: return done({0, cred.egid});
    case B_getpid: return done({0, static_cast<uint32_t>(proc::self_pid()), static_cast<uint32_t>(proc::parent_pid())});
    case B_getppid: return done({0, static_cast<uint32_t>(proc::parent_pid())});
    case B_issetugid: return done({0, cred.changed});
    // As root these set all three ids, otherwise the effective one.
    case B_setuid: return done({cred.euid ? change_user(kKeep, w0, kKeep) : change_user(w0, w0, w0)});
    case B_setgid: return done({cred.euid ? change_group(kKeep, w0, kKeep) : change_group(w0, w0, w0)});
    case B_seteuid: return done({change_user(kKeep, w0, kKeep)});
    case B_setegid: return done({change_group(kKeep, w0, kKeep)});
    case B_setreuid: return done({change_user(w0, w1, w0 != kKeep || w1 != kKeep ? (w1 != kKeep ? w1 : cred.euid) : kKeep)});
    case B_setregid: return done({change_group(w0, w1, w0 != kKeep || w1 != kKeep ? (w1 != kKeep ? w1 : cred.egid) : kKeep)});
    case B_getgroups: return done(get_groups(w0, a[1]));
    case B_setgroups: case B_initgroups: return done({set_groups(w0, a[1])});
    case B_settid: case B_settid_with_pid: return done({});
    case B_gettid: return done({kEsrch});  // the thread has no identity of its own
    case B_getlogin: {
      const char* const name = cred.ruid != 501 ? "root" : idroid::identity::mac() ? "darwin" : "mobile";
      const size_t n = strlen(name) + 1;
      return done({w1 < n ? kErange : space::copy_out(a[0], name, n) ? 0 : kEfault});
    }
    case B_setlogin: return done({cred.euid ? kEperm : 0});
    case B_getpgrp: return done({0, static_cast<uint32_t>(proc::group_of_pid(proc::self_pid()))});
    case B_getpgid: case B_getsid: {
      const int32_t pid = pid_or_self(a[0]);
      const int32_t value = number == B_getpgid ? proc::group_of_pid(pid) : proc::session_of_pid(pid);
      return done(value < 0 ? Result{kEsrch} : Result{0, static_cast<uint32_t>(value)});
    }
    case B_setpgid: return done({proc::set_group(pid_or_self(a[0]), static_cast<int32_t>(w1))});
    case B_setsid: {
      const int error = proc::new_session();
      return done({error, static_cast<uint32_t>(proc::self_pid())});
    }
    case B_persona: return done(persona(a));
    default: return false;
  }
}

// As XNU's bank_task_can_adopt_persona: only system personas act as others, and only as those
// of their user. The message lock is held here, so the process table's must not be taken.
bool adoptable(uint32_t persona) {
  const uint32_t own = proc::persona();
  if (persona == own) return true;
  constexpr int32_t kSystem = 4, kSystemProxy = 6;
  Persona mine, other;
  if (!find_persona(own, &mine) || (mine.type != kSystem && mine.type != kSystemProxy)) return false;
  return mine.uid == kKeep || (find_persona(persona, &other) && other.uid == mine.uid);
}

}  // namespace idw::ikernel::identity

bool idroid::trap::persona_adoptable(uint32_t persona) { return idw::ikernel::identity::adoptable(persona); }
