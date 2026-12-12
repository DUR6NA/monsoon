monsoon_library(net
  DEPS mn::base
  SYSLIBS_WIN ws2_32 mswsock iphlpapi secur32 crypt32 ncrypt
  SYSLIBS_UNIX dl pthread)
monsoon_tests(net)
