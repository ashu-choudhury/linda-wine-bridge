.PHONY: all build install test package clean

all: build

build:
	./build.sh build

install:
	./build.sh install

test:
	./build.sh test

package:
	./build.sh package

clean:
	./build.sh clean
