monsoon_library(base
  SYSLIBS_WIN ws2_32 bcrypt
  SYSLIBS_UNIX pthread)
monsoon_tests(base)
