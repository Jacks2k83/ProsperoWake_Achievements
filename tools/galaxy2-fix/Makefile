ifdef PS5_PAYLOAD_SDK
    include $(PS5_PAYLOAD_SDK)/toolchain/prospero.mk
else
    $(error PS5_PAYLOAD_SDK is undefined)
endif

ELF := prepara-galaxy2.elf vigila-galaxy2.elf
CFLAGS := -Wall -O2

all: $(ELF)

prepara-galaxy2.elf: main.c
	$(CC) $(CFLAGS) -o $@ $^

vigila-galaxy2.elf: vigila.c
	$(CC) $(CFLAGS) -o $@ $^

clean:
	rm -f $(ELF)
