CC ?= gcc
CFLAGS ?= -O2 -Wall -Wextra -std=c99
LDFLAGS ?=

all: meetup-display

meetup-display: meetup-display.c meetup-fonts.h
	$(CC) $(CFLAGS) -std=c99 -Wall -Wextra -o $@ meetup-display.c $(LDFLAGS) -lm

test-meetup-display: test-meetup-display.c meetup-display.c meetup-fonts.h
	$(CC) $(CFLAGS) -std=c99 -Wall -Wextra -o $@ test-meetup-display.c $(LDFLAGS) -lm

check: test-meetup-display
	./test-meetup-display

clean:
	rm -f meetup-display test-meetup-display

.PHONY: all check clean
