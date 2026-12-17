-- Named resource limits for Ned. Each call creates a separate set of factories.
local L4 = require("L4")
local loader = L4.default_loader
local domains = {}
local limits = {
  applications = { mib=12, kib=768, priority=20 },
  shell        = { mib=4,  kib=256, priority=20 },
  drivers      = { mib=4,  kib=384, priority=30 },
  controller   = { mib=2,  kib=128, priority=81, pinned=true },
  input        = { mib=2,  kib=128, priority=80, pinned=true },
  load         = { mib=2,  kib=128, priority=1,  pinned=true },
  watchdog     = { mib=2,  kib=128, priority=101, pinned=true },
  manager      = { mib=2,  kib=192, priority=100, pinned=true },
  participant  = { mib=2,  kib=128, priority=1,   pinned=true },
  irq          = { mib=2,  kib=128, priority=85,  pinned=true },
}

function domains.scheduler(cpus, ceiling)
  return loader:create_sched_proxy{
    prio_limit=ceiling, cpus=L4.Cpu_set:new(cpus)
  }:m("rws")
end

function domains.start(name, config, command, env)
  local p = assert(limits[name], "Unknown resource domain " .. name)
  local mem = L4.Env.user_factory:create(L4.Proto.Factory, p.mib * 1024 * 1024):m("rws")
  config.mem, config.rm_fab = mem, mem
  config.factory = L4.Env.factory:create(L4.Proto.Factory, p.kib * 1024):m("rws")
  config.scheduler = domains.scheduler(config.cpus or 0, p.priority)
  if p.pinned then
    config.ldr_flags = L4.Ldr_flags.eager_map | L4.Ldr_flags.pinned_segs
  end
  return loader:start(config, command, env)
end

return domains
