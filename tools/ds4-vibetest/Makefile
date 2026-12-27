include $(PS5_PAYLOAD_SDK)/toolchain/prospero.mk
CFLAGS += -D__PROSPERO__ -Wall -Wextra -O2 -fPIC -fno-stack-protector
all: ds4-vibetest.elf
ds4-vibetest.elf: vibetest.c
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS) -lSceUserService -lkernel_web -lSceLibcInternal
