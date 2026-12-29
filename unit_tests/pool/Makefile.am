# Unit tests (CppUnit) for the pool layer, through the public API only: the
# LVM Fixture images in test/vm/fixtures/lvm/ and their records (the
# generator's .volumes files). See docs/llm/vs-and-pool.md ("Unit tests").
#
# The file systems on the volumes are walked with the validation setup's
# harness and compared with their Manifests by the comparison step
# (test/vm/harness/, test/vm/manifest/), as the validate command does.
VM_DIR = $(top_srcdir)/test/vm
AM_CPPFLAGS = -I$(top_builddir) -I$(top_srcdir) -I$(VM_DIR)/manifest \
    -I$(VM_DIR)/harness $(CPPUNIT_CFLAGS) \
    -DPOOL_TEST_DATA_DIR='"$(abs_builddir)"'
AM_CXXFLAGS += -Wno-unused-command-line-argument
LDADD = ../../tsk/libtsk.la $(CPPUNIT_LIBS)
AM_LDFLAGS = -static

TESTS = test_pool

check_PROGRAMS = test_pool

test_pool_SOURCES = test_pool.cpp pool_test_data.h lvm_fixture.cpp \
    lvm_fixture.h lvm_fixture_test.cpp lvm_open_test.cpp auto_pool_test.cpp \
    lvm_read_test.cpp changed_image.h lvm_patch.h lvm_hardening_test.cpp \
    alloc_hook.cpp alloc_hook.h fs_location_test.cpp vm_harness.cpp \
    vm_manifest.cpp vm_compare.cpp vm_sha256.cpp

# Test data, made before the tests run: the LVM Fixture images, their
# records and Manifests unpacked into lvm/ (xz -d writes the images sparse),
# the XFS Fixture image v5's Manifest, which the record of the fixture
# "single" names as ../xfs/v5.manifest, into xfs/, and the APFS container
# (test/vm/fixtures/apfs/) into apfs/. Nothing here is committed.
LVM_FIXTURE_DIR = $(VM_DIR)/fixtures/lvm
LVM_FIXTURE_FILES = \
    $(LVM_FIXTURE_DIR)/single.img.xz $(LVM_FIXTURE_DIR)/single.volumes \
    $(LVM_FIXTURE_DIR)/single-ext4.manifest.xz \
    $(LVM_FIXTURE_DIR)/segments.img.xz $(LVM_FIXTURE_DIR)/segments.volumes \
    $(LVM_FIXTURE_DIR)/segments-scattered.manifest.xz \
    $(LVM_FIXTURE_DIR)/spanning-pv0.img.xz \
    $(LVM_FIXTURE_DIR)/spanning-pv1.img.xz \
    $(LVM_FIXTURE_DIR)/spanning.volumes \
    $(LVM_FIXTURE_DIR)/spanning-onpv0.manifest.xz \
    $(LVM_FIXTURE_DIR)/spanning-span.manifest.xz \
    $(LVM_FIXTURE_DIR)/spanning-onpv1.manifest.xz \
    $(LVM_FIXTURE_DIR)/striped-pv0.img.xz $(LVM_FIXTURE_DIR)/striped-pv1.img.xz \
    $(LVM_FIXTURE_DIR)/striped.volumes \
    $(LVM_FIXTURE_DIR)/striped-stripe64k.manifest.xz \
    $(LVM_FIXTURE_DIR)/striped-stripe4k.manifest.xz \
    $(LVM_FIXTURE_DIR)/striped-mixed.manifest.xz \
    $(LVM_FIXTURE_DIR)/hidden.img.xz $(LVM_FIXTURE_DIR)/hidden.volumes \
    $(LVM_FIXTURE_DIR)/hidden-data.manifest.xz \
    $(LVM_FIXTURE_DIR)/partition.img.xz $(LVM_FIXTURE_DIR)/partition.volumes \
    $(LVM_FIXTURE_DIR)/partition-inpart.manifest.xz \
    $(LVM_FIXTURE_DIR)/nomda-pv0.img.xz $(LVM_FIXTURE_DIR)/nomda-pv1.img.xz \
    $(LVM_FIXTURE_DIR)/nomda.volumes \
    $(LVM_FIXTURE_DIR)/nomda-onpv0.manifest.xz \
    $(LVM_FIXTURE_DIR)/nomda-onpv1.manifest.xz \
    $(LVM_FIXTURE_DIR)/wrapped.img.xz $(LVM_FIXTURE_DIR)/wrapped.volumes \
    $(LVM_FIXTURE_DIR)/wrapped-data.manifest.xz \
    $(LVM_FIXTURE_DIR)/stale.img.xz $(LVM_FIXTURE_DIR)/stale.volumes \
    $(LVM_FIXTURE_DIR)/stale-first.manifest.xz \
    $(LVM_FIXTURE_DIR)/stale-second.manifest.xz \
    $(VM_DIR)/fixtures/xfs/v5.manifest.xz \
    $(VM_DIR)/fixtures/apfs/container.img.xz

check_DATA = lvm-fixtures.stamp

lvm-fixtures.stamp: $(LVM_FIXTURE_FILES)
	rm -rf lvm lvm.tmp xfs xfs.tmp apfs apfs.tmp
	mkdir lvm.tmp xfs.tmp apfs.tmp
	for f in $(LVM_FIXTURE_FILES); do \
	    case $$f in \
	    */xfs/*) cp $$f xfs.tmp/ ;; \
	    */apfs/*) cp $$f apfs.tmp/ ;; \
	    *) cp $$f lvm.tmp/ ;; \
	    esac || exit 1; \
	done
	for f in lvm.tmp/*.xz xfs.tmp/*.xz apfs.tmp/*.xz; do xz -d $$f || exit 1; done
	mv lvm.tmp lvm
	mv xfs.tmp xfs
	mv apfs.tmp apfs
	touch $@

# The tests under valgrind: any error and any leak fails, but for the
# upstream leaks listed in valgrind.supp.
check-valgrind: test_pool$(EXEEXT) lvm-fixtures.stamp
	valgrind --error-exitcode=1 --leak-check=full \
	    --errors-for-leak-kinds=definite,indirect,possible \
	    --suppressions=$(srcdir)/valgrind.supp ./test_pool$(EXEEXT)

.PHONY: check-valgrind

EXTRA_DIST = valgrind.supp

CLEANFILES = lvm-fixtures.stamp

MAINTAINERCLEANFILES = Makefile.in

clean-local:
	-rm -rf lvm lvm.tmp xfs xfs.tmp apfs apfs.tmp
