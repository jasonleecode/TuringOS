-- Exclusive PL031 alarm for the ARM virt interrupt test.
Io.hw_add_devices(function()
  pl031 = Io.Hw.Device(function()
    compatible = { "arm,pl031", "arm,primecell" };
    Resource.reg0 = Io.Res.mmio(0x9010000, 0x9010fff);
    Resource.irq0 = Io.Res.irq(32 + 2, Io.Resource.Irq_type_level_high);
  end)
end)
local hw = Io.system_bus()
Io.add_vbusses {
  vbus_rtc = Io.Vi.System_bus(function()
    RTC = wrap(hw:match("arm,pl031"))
  end),
}
