NAME    := esocket
CFLAGS  ?= -O2 -g
CFLAGS  += -std=gnu11 -Wall -Wextra
PREFIX  ?= /usr/local

SRCS    := src/main.c src/proxy.c src/sniff.c
OBJS    := $(SRCS:.c=.o)

.PHONY: all clean install uninstall test

all: $(NAME)

$(NAME): $(OBJS)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $^

src/%.o: src/%.c src/*.h
	$(CC) $(CFLAGS) -c -o $@ $<

tests/test_sniff: tests/test_sniff.c src/sniff.c src/sniff.h
	# -Wno-nonnull: GCC 在开启 sanitizer 后对 memmem 的误报
	$(CC) $(CFLAGS) -Wno-nonnull -fsanitize=address,undefined -o $@ tests/test_sniff.c src/sniff.c

test: $(NAME) tests/test_sniff
	./tests/test_sniff
	bash tests/e2e.sh

clean:
	rm -f $(NAME) $(OBJS) tests/test_sniff

install: $(NAME)
	install -Dm755 $(NAME) $(DESTDIR)$(PREFIX)/bin/$(NAME)

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/$(NAME)
