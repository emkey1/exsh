#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "common/env_snapshot.h"

static void clearTestVars(void) {
    unsetenv("PSCAL_ENV_SNAPSHOT_AA");
    unsetenv("PSCAL_ENV_SNAPSHOT_BB");
    unsetenv("PSCAL_ENV_SNAPSHOT_CC");
    unsetenv("PSCAL_ENV_SNAPSHOT_DD");
}

static void assertVarEquals(const char *name, const char *expected) {
    const char *value = getenv(name);
    assert(value != NULL);
    assert(strcmp(value, expected) == 0);
}

static void testRestoreRemovesAddedVars(void) {
    PscalEnvSnapshot snapshot = {0};

    clearTestVars();
    assert(setenv("PSCAL_ENV_SNAPSHOT_AA", "1", 1) == 0);
    assert(setenv("PSCAL_ENV_SNAPSHOT_BB", "1", 1) == 0);
    assert(pscalEnvSnapshotTake(&snapshot));

    assert(setenv("PSCAL_ENV_SNAPSHOT_CC", "1", 1) == 0);
    assert(setenv("PSCAL_ENV_SNAPSHOT_DD", "1", 1) == 0);
    assert(pscalEnvSnapshotRestore(&snapshot));

    assertVarEquals("PSCAL_ENV_SNAPSHOT_AA", "1");
    assertVarEquals("PSCAL_ENV_SNAPSHOT_BB", "1");
    assert(getenv("PSCAL_ENV_SNAPSHOT_CC") == NULL);
    assert(getenv("PSCAL_ENV_SNAPSHOT_DD") == NULL);
    clearTestVars();
}

static void testRestoreOverwrittenValues(void) {
    PscalEnvSnapshot snapshot = {0};

    clearTestVars();
    assert(setenv("PSCAL_ENV_SNAPSHOT_AA", "before", 1) == 0);
    assert(pscalEnvSnapshotTake(&snapshot));

    assert(setenv("PSCAL_ENV_SNAPSHOT_AA", "after", 1) == 0);
    assert(pscalEnvSnapshotRestore(&snapshot));

    assertVarEquals("PSCAL_ENV_SNAPSHOT_AA", "before");
    clearTestVars();
}

/* A value that somebody has got from getenv stays readable for a while after it is replaced, and what libc set itself can
 * be replaced and unset as well. */
static void testSetAndUnset(void) {
    clearTestVars();
    assert(pscalEnvSet("PSCAL_ENV_SNAPSHOT_AA", "first") == 0);
    const char *first = getenv("PSCAL_ENV_SNAPSHOT_AA");
    char value[32];
    for (int i = 0; i < 40; ++i) {
        snprintf(value, sizeof(value), "%d", i);
        assert(pscalEnvSet("PSCAL_ENV_SNAPSHOT_AA", value) == 0);
    }
    assert(strcmp(first, "first") == 0);
    assertVarEquals("PSCAL_ENV_SNAPSHOT_AA", "39");
    for (int i = 0; i < 20000; ++i) {
        snprintf(value, sizeof(value), "%d", i);
        assert(pscalEnvSet("PSCAL_ENV_SNAPSHOT_AA", value) == 0);
    }
    assertVarEquals("PSCAL_ENV_SNAPSHOT_AA", "19999");

    assert(setenv("PSCAL_ENV_SNAPSHOT_AA", "libc", 1) == 0);
    assert(setenv("PSCAL_ENV_SNAPSHOT_BB", "libc", 1) == 0);
    assertVarEquals("PSCAL_ENV_SNAPSHOT_AA", "libc");
    assert(pscalEnvSet("PSCAL_ENV_SNAPSHOT_AA", "ours") == 0);
    assert(pscalEnvSet("PSCAL_ENV_SNAPSHOT_BB", "") == 0);
    assertVarEquals("PSCAL_ENV_SNAPSHOT_AA", "ours");
    assertVarEquals("PSCAL_ENV_SNAPSHOT_BB", "");
    assert(pscalEnvUnset("PSCAL_ENV_SNAPSHOT_AA") == 0);
    assert(unsetenv("PSCAL_ENV_SNAPSHOT_BB") == 0);
    assert(pscalEnvUnset("PSCAL_ENV_SNAPSHOT_CC") == 0);
    assert(getenv("PSCAL_ENV_SNAPSHOT_AA") == NULL && getenv("PSCAL_ENV_SNAPSHOT_BB") == NULL);

    /* Nothing changes for a name that can't be one. */
    assert(pscalEnvSet("A=B", "x") != 0 && pscalEnvSet("", "x") != 0);
}

int main(void) {
    testSetAndUnset();
    testRestoreRemovesAddedVars();
    testRestoreOverwrittenValues();
    puts("env snapshot restore tests passed");
    return 0;
}
