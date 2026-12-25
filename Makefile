CC      ?= cc
CFLAGS  ?= -O2 -Wall -Wextra -ffp-contract=off -fopenmp-simd

tx/rp1tx: tx/rp1tx.c kernel/rp1fm.h
	$(CC) $(CFLAGS) -o $@ $< -lm -pthread

CHECKS = exact preemph stereo rds extras scroll live region
check: $(CHECKS:%=check-%)
$(CHECKS:%=check-%): check-%: tx/rp1tx
	@python3 bench/check_rp1tx.py $*

clean:
	rm -f tx/rp1tx

.PHONY: check clean $(CHECKS:%=check-%)
