#include <gyldan/journal/format.h>

int other() {
    return gyldan::journal::encode_header({}).size() == 64 ? 0 : 1;
}
