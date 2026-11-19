# overlayfs: union translator for GNU/Hurd with Linux overlayfs behaviour.

HOSTCC ?= cc

# The modules with no Hurd header in them.  `make check` builds them
# with the host compiler.
PURE = merge.c wire.c ino.c

check: tests/check
	tests/check

tests/check: tests/check.c $(PURE) overlayfs.h layer.h merge.h ino.h
	$(HOSTCC) -std=gnu11 -Wall -Wextra -g -O1 -D_GNU_SOURCE \
	    -fsanitize=address,undefined -I. tests/check.c $(PURE) -o $@

clean:
	rm -f tests/check

.PHONY: check clean
