# The fake G7, built for the host from the top of the tree:
#   make -C test/fakeg7          the engine (build/test/fakeg7/fakeg7)
#   make -C test/fakeg7 check    Pancra's Dexcom driver against it
# fakeg7.py runs the engine behind a BlueZ peripheral; see its header.

TOP  := ../..
OUT  := $(TOP)/build/test/fakeg7
CC   ?= cc
WARN := -Werror -Wall -Wextra -Wshadow -Wpointer-arith -Wstrict-prototypes \
  -Wmissing-prototypes -Wwrite-strings -Wvla -Wformat=2 -Wundef -Wcast-qual \
  -Wdouble-promotion -Wswitch-enum -Wredundant-decls
FLAGS := $(WARN) -O1 -g -std=c11 -D_XOPEN_SOURCE=700 -MMD -MP \
  -iquote . -iquote $(TOP)/app -iquote $(TOP)/lib

# The crypto and decoders the sensor and the driver share with the app.
LIB := lib/jpake.c lib/p256.c lib/ecdsa.c lib/aes.c lib/sha256.c lib/ct.c \
  lib/rand.c lib/randunix.c app/dexcom.c app/dexdata.c
# The driver under test, and the app files it leans on.
DRV := app/dexproto.c app/dexlink.c app/scanlogic.c app/senslogic.c \
  app/util.c

LIB_OBJ := $(patsubst %.c,$(OUT)/%.o,$(LIB))
DRV_OBJ := $(patsubst %.c,$(OUT)/%.o,$(DRV))

.PHONY: all check clean
all: $(OUT)/fakeg7

check: $(OUT)/g7test
	$(OUT)/g7test

$(OUT)/fakeg7: $(OUT)/g7.o $(OUT)/fakeg7.o $(LIB_OBJ)
	$(CC) -o $@ $^ -lm

$(OUT)/g7test: $(OUT)/g7.o $(OUT)/g7test.o $(LIB_OBJ) $(DRV_OBJ)
	$(CC) -o $@ $^ -lm -lpthread

$(OUT)/%.o: %.c
	@mkdir -p $(@D)
	$(CC) $(FLAGS) -c -o $@ $<

$(OUT)/app/%.o $(OUT)/lib/%.o: $(OUT)/%.o
$(OUT)/app/%.o: $(TOP)/app/%.c
	@mkdir -p $(@D)
	$(CC) $(FLAGS) -c -o $@ $<
$(OUT)/lib/%.o: $(TOP)/lib/%.c
	@mkdir -p $(@D)
	$(CC) $(FLAGS) -c -o $@ $<

clean:
	rm -rf $(OUT)

-include $(wildcard $(OUT)/*.d $(OUT)/*/*.d)
