CC := gcc
CFLAGS := -std=gnu11 -O2 -Wall -Wextra -Wno-unused-parameter -D_GNU_SOURCE
LDLIBS = -lm -lpthread

SRC = src/thermal.c src/json.c src/server.c
OBJ = $(SRC:.c=.o)
BIN = wafer-server

.PHONY: all clean run check docker-build

all: $(BIN)

$(BIN): $(OBJ)
	$(CC) $(CFLAGS) -o $@ $(OBJ) $(LDLIBS)

src/%.o: src/%.c src/thermal.h src/json.h
	$(CC) $(CFLAGS) -c -o $@ $<

run: $(BIN)
	./$(BIN) --web web --data ./.wafer-data --port 8080

check: $(BIN)
	bash scripts/selfcheck.sh

clean:
	rm -f $(OBJ) $(BIN)
	rm -rf .wafer-data

docker-build:
	docker compose build

docker-up:
	docker compose up --build
