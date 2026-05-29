CC ?= gcc
CFLAGS ?= -O2 -g -Wall -Wextra -std=c99 -pthread
LDLIBS := -lX11 -lXtst -lXi

TARGET := swword
SRC := swword.c

all: $(TARGET)

$(TARGET): $(SRC)
	$(CC) $(CFLAGS) $(CPPFLAGS) $(SRC) -o $(TARGET) $(LDLIBS)

clean:
	rm -f $(TARGET)

.PHONY: all clean
