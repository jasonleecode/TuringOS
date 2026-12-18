-- vim:set ft=lua:
-- TuringOS native_shell for BeagleBone Black (AM335x)
-- Each image includes only its own storage bus. ROM authentication remains
-- available if the removable volume is absent or cannot be mounted.
local storage_io, medium = ...

local L4 = package.loaded["L4"] or require("L4")
local domains = dofile("rom/domains.lua")
local l   = L4.default_loader

-- 1. Start io server with BBB hardware config
--    Expose the selected MMC controller separately from GPIO, I2C and RTC.
local io_buses = {
  vbus_hw  = l:new_channel(),
  vbus_mmc = l:new_channel(),
  vbus_rtc = l:new_channel(),
}

l:start({
  caps = {
    vbus_hw  = io_buses.vbus_hw:svr(),
    vbus_mmc = io_buses.vbus_mmc:svr(),
    vbus_rtc = io_buses.vbus_rtc:svr(),
    icu      = L4.Env.icu,
    sigma0   = L4.Env.sigma0,
  },
  log      = { "io", "red" },
  l4re_dbg = L4.Dbg.Warn,
}, "rom/io rom/bbb-hw.io " .. storage_io)

-- 2. Start RTC server: probes AM335x RTC, announces "rtc" capability
local rtc_ch = l:new_channel()

l:start({
  caps = {
    vbus = io_buses.vbus_rtc,
    rtc  = rtc_ch:svr(),
  },
  log      = { "rtc", "yellow" },
  l4re_dbg = L4.Dbg.Warn,
}, "rom/rtc")

local auth = l:new_channel()
l:start({ caps = { svr = auth:svr() } }, "rom/authd --rom-credentials")

-- 3. The filesystem owns only the selected controller. Keep /tmp and /run
-- in shell-local RAM, independently of the data partition.
local disk = l:new_channel()
l:start({
  caps = { vbus = io_buses.vbus_mmc, svr = disk:svr() },
  log = { "storage", "boot" },
}, "rom/ext4fs --bbb-" .. medium)

local syslog = l:new_channel()
l:start({
  caps = { ext4 = disk, svr = syslog:svr() },
  log = { "syslogd", "boot" },
}, "rom/syslogd")

-- 4. Start the serial shell.
domains.start("shell", {
  caps = {
    authd   = auth,
    ext4    = disk,
    syslogd = syslog,
    rtc     = rtc_ch,
  },
  log      = L4.Env.log,
  l4re_dbg = L4.Dbg.Warn,
}, "rom/native_shell", { TZ = "CST-8" })
