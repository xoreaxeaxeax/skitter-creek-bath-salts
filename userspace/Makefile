CC     := gcc
CFLAGS := -I../kernel

TARGETS := dram_alias dram_read dram_dump dram_poke dram_state dram_carveouts platform_check

default: $(TARGETS)

%: %.c
	$(CC) $(CFLAGS) $< -o $@

clean:
	rm -f $(TARGETS)
