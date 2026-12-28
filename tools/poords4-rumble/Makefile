include $(PS5_PAYLOAD_SDK)/toolchain/prospero.mk
CFLAGS += -D__PROSPERO__ -Wall -Wextra -O2 -fPIC -fno-stack-protector
poords4-rumble-applier.elf: applier.c
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS) -lSceUserService -lkernel_web -lSceLibcInternal
