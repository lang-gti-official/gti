# Read by ctest itself before it runs anything, so every test inherits this.
# A caller's namespace stays.
if(NOT DEFINED ENV{GTI_MACRO_CACHE_NAMESPACE})
  string(RANDOM LENGTH 64 ALPHABET "0123456789abcdef" gti_macro_namespace)
  set(ENV{GTI_MACRO_CACHE_NAMESPACE} "${gti_macro_namespace}")
  set(ENV{GTI_TEST_MACRO_CACHE_NAMESPACE} "${gti_macro_namespace}")
endif()
