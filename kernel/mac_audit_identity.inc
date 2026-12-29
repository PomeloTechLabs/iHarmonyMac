// SPDX-License-Identifier: GPL-3.0-or-later
// Included in idroid::proc after the process and session tables.
AuditInfo audit_info() {
  shm::Hold hold(g->audit_lock);
  const auto* session = self().audit.load(std::memory_order_relaxed);
  return session ? session->info : AuditInfo{};
}

bool task_audit_token(int32_t pid, uint32_t token[8]) {
  shm::Hold hold(g->lock);
  const Proc* target = by_pid(pid);
  if (!target || target->exited) return false;
  shm::Hold audit_hold(g->audit_lock);
  const auto* session = target->audit.load(std::memory_order_acquire);
  if (!session) return false;
  const auto& cr = target->cred;
  const uint32_t fields[] = {session->info.audit_uid, cr.euid, cr.egid, cr.ruid, cr.rgid,
                             static_cast<uint32_t>(pid), session->info.session, 1 + target->execs.load()};
  memcpy(token, fields, sizeof fields);
  return true;
}

// Keep the credential and audit identity independent. Never write a stale
// snapshot of session flags or terminal data over a concurrent change.
int set_audit_uid(uint32_t uid) {
  if (cred().euid!=0) return d::EPERM_;
  shm::Hold hold(g->audit_lock);
  auto* session=self().audit.load(std::memory_order_relaxed);
  if (!session) return d::EINVAL_;
  auto& info=session->info;
  if (uid==info.audit_uid) return 0;
  if (info.audit_uid!=UINT32_MAX) return d::EINVAL_;
  info.audit_uid=uid;
  audit_device::publish(audit_device::Update,info,self().pid,self().cred);
  return 0;
}

int audit_info_for_pid(int32_t pid,AuditInfo& info) {
  if (cred().euid!=0) return d::EPERM_;
  if (pid<=0) return d::EINVAL_;
  shm::Hold hold(g->lock);
  const auto* p=by_pid(pid);
  if (!p || p->exited || p->task_gone) return d::ESRCH_;
  shm::Hold audit_hold(g->audit_lock);
  const auto* session=p->audit.load(std::memory_order_acquire);
  if (!session) return d::ESRCH_;
  info=session->info;
  return 0;
}
