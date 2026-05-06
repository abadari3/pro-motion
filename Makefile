UNAME    := $(shell uname)
SRC_DIR  := src
PI_HOST  := ananda@raspberrypi.local
BINARY   := webcam
IMAGE    := webcam-dev

ifeq ($(UNAME), Darwin)
    BUILD_DIR := build-mac
else
    BUILD_DIR := build
endif

.PHONY: all clean rebuild image pi deploy run

all:
	@mkdir -p $(BUILD_DIR)
	@cd $(BUILD_DIR) && cmake ../$(SRC_DIR)
	@cmake --build $(BUILD_DIR)

clean:
	rm -rf $(BUILD_DIR)

rebuild: clean all

image:
	container build --tag $(IMAGE) .

pi:
	container run --rm -v "$(PWD)":/project $(IMAGE) sh -c "mkdir -p build && cd build && cmake -DCMAKE_BUILD_TYPE=Release ../src && cmake --build . 2>&1 | grep -v gmake"

deploy:
	scp ./build/$(BINARY) $(PI_HOST):~

run:
	ssh -t $(PI_HOST) "~/$(BINARY)"
