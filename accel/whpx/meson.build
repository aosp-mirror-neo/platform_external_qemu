whpx_ss = ss.source_set()
whpx_ss.add(files(
  'whpx-accel-ops.c',
))
# x86_64 Windows uses the legacy monolithic target/i386/whpx/whpx-all.c.
whpx_ss.add(when: 'TARGET_AARCH64', if_true: files('whpx-common.c'))

specific_ss.add_all(when: 'CONFIG_WHPX', if_true: whpx_ss)
