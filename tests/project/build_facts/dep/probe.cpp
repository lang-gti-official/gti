#ifdef CLIENT
#error client flag leaked into dependency
#endif
extern "C" int dependency(void) {
#ifdef LOCAL
  return 1;
#elif defined(EXPLICIT)
  return 2;
#else
  return 0;
#endif
}
