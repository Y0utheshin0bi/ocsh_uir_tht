CC      = gcc
CFLAGS  = -Wall -Wextra -O2
TARGET  = ocsh
SRC     = ocsh.c

all: $(TARGET)

$(TARGET): $(SRC)
	$(CC) $(CFLAGS) -o $@ $<

run: $(TARGET)
	./$(TARGET)

clean:
	rm -f $(TARGET)

.PHONY: all run clean
