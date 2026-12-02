# 独立于 umdk 源码树编译，只依赖已安装的 umdk-urma 头文件和 liburma
#   默认头文件:  /usr/include/ub/umdk/urma   (umdk rpm/make install 的安装位置)
#   默认库:      /usr/lib64/liburma.so
# 用源码树头文件编译:  make URMA_INC="-I<umdk>/src/urma/lib/urma/core/include"
# 指定库目录:          make URMA_LIB=-L/path/to/lib

CC       ?= gcc
URMA_INC ?= -I/usr/include/ub/umdk/urma
URMA_LIB ?= -L/usr/lib64
ARCH     := $(shell uname -m)
ifeq ($(ARCH),aarch64)
  MARCH ?= -mcpu=native
else
  MARCH ?= -march=native
endif

CFLAGS  ?= -O3 $(MARCH) -std=gnu11 -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers
LDFLAGS ?=
LIBS     = $(URMA_LIB) -lurma -lpthread

TARGET = urma_read_qps

all: $(TARGET)

$(TARGET): urma_read_qps.c
	$(CC) $(CFLAGS) $(URMA_INC) -o $@ $< $(LDFLAGS) $(LIBS)

clean:
	rm -f $(TARGET)

.PHONY: all clean
