CC       = gcc
DEPS_DIR = ../deps

INC = -I$(DEPS_DIR)/include -I$(DEPS_DIR)/onnxruntime/include
LIB = -L$(DEPS_DIR)/lib -L$(DEPS_DIR)/onnxruntime/lib
LNK = -ltokenizers_c -lonnxruntime -lpthread -ldl -lm
RPATH = -Wl,-rpath,$(DEPS_DIR)/onnxruntime/lib
CFLAGS = -g $(INC) $(LIB) $(LNK) $(RPATH) -Wno-unused-result

TARGETS = demo/demo similarity/similarity_demo

.PHONY: all clean

all: $(TARGETS)

demo/demo: demo/demo.c
	$(CC) $^ -o $@ $(CFLAGS)

similarity/similarity_demo: similarity/similarity_demo.c
	$(CC) $^ -o $@ $(CFLAGS)

clean:
	rm -f demo/demo similarity/similarity_demo
