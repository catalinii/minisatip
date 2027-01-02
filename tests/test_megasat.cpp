#include "megasat.h"
#include "minisatip.h"
#include "utils/testing.h"

int test_clamp_read_len() {
    ASSERT_EQUAL(megasat_clamp_read_len(0), static_cast<size_t>(0),
                 "0 clamps to 0");
    ASSERT_EQUAL(megasat_clamp_read_len(187), static_cast<size_t>(0),
                 "partial frame");
    ASSERT_EQUAL(megasat_clamp_read_len(238), static_cast<size_t>(188),
                 "aligns down");
    ASSERT_EQUAL(megasat_clamp_read_len(1024 * 1024),
                 static_cast<size_t>(188 * 1024), "clamps max");
    return 0;
}

int test_is_tb100_nonexistent() {
    ASSERT_EQUAL(megasat_is_tb100(99), 0, "non-existent adapter is not tb100");
    return 0;
}

int main() {
    TEST_FUNC(test_clamp_read_len(), "test_clamp_read_len");
    TEST_FUNC(test_is_tb100_nonexistent(), "test_is_tb100_nonexistent");
    return 0;
}
