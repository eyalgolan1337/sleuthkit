AM_CPPFLAGS = $(OPENSSL_INCLUDES) -I../.. -I$(srcdir)/../.. -Wall
AM_CXXFLAGS = -Wall -Wextra -Werror
EXTRA_DIST = .indent.pro lvm_pool_compat.cpp lvm_pool.cpp

noinst_LTLIBRARIES = libtskpool.la
libtskpool_la_SOURCES = pool_open.cpp pool_read.cpp pool_types.cpp \
	apfs_pool_compat.cpp apfs_pool.cpp \
	img_bfio_handle.c img_bfio_handle.h \
	lvm2_metadata.cpp lvm2_metadata.hpp lvm2_pool.cpp lvm2_pool_compat.hpp

indent:
	indent *.c *.cpp *.h *.hpp

clean-local:
	-rm -f *.c~ *.cpp~ *.h~ *.hpp~
