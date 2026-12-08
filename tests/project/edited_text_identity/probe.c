#include <stdint.h>
#include <string.h>

typedef struct {
  const char *data;
  uint64_t length;
} gti_c_string_view;

int inspect_text(gti_c_string_view value, const char *first,
                 const char *second) {
  if (value.data == first && value.length == 3 && strcmp(first, "one") == 0)
    return 11;
  if (value.data == second && value.length == 6 &&
      strcmp(second, "second") == 0)
    return 22;
  return 1;
}
