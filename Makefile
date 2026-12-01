# Important stuff
CFLAGS = -static-libgcc
LIBS = -luuid -ldxguid -ldinput -ldinput8 -lhid -lcfgmgr32 -lsetupapi -lwbemuuid -lole32 -loleaut32 -lhidapi

# (maybe) distro-specific stuff
MINGW32 = i686-w64-mingw32
MINGW64 = x86_64-w64-mingw32
BIN = /usr/bin
USR = /usr
LIB = lib/			# used in as ${USR}/${MINGWxy}/${LIB}
INCLUDE = include/	# used in as ${USR}/${MINGWxy}/${INCLUDE}

# Computed
GCC32 = ${BIN}/${MINGW32}-gcc
INCLUDE_DIR32 = -I${USR}/${MINGW32}/include -Idumbxinputemu -Ihidapi-win/include
LIB_DIR32 = -L${USR}/${MINGW32}/lib/ -Lhidapi-win/x86

GCC64 = ${BIN}/${MINGW64}-gcc
INCLUDE_DIR64 = -I${USR}/${MINGW64}/include -Idumbxinputemu -Ihidapi-win/include
LIB_DIR64 = -L${USR}/${MINGW64}/lib/ -Lhidapi-win/x64

.PHONY: default
default: 32bit 64bit

# ---- Targets -------

%.32.o: %.c
	${GCC32} ${CFLAGS} ${INCLUDE_DIR32} ${LIB_DIR32} -c $? -o $@

%.64.o: %.c
	${GCC64} ${CFLAGS} ${INCLUDE_DIR64} ${LIB_DIR64} -c $? -o $@

%.32.o: %.cpp
	${GCC32} ${CFLAGS} ${INCLUDE_DIR32} ${LIB_DIR32} -c $? -o $@

%.64.o: %.cpp
	${GCC64} ${CFLAGS} ${INCLUDE_DIR64} ${LIB_DIR64} -c $? -o $@

# ------ 32 bit

build/32/xinput1_1.dll: xinput1_1/exports.def dumbxinputemu/dinput_input.32.o xinput1_1/xinput1_1.32.o
	mkdir -p build/32/
	${GCC32} --shared ${CFLAGS} ${INCLUDE_DIR32} ${LIB_DIR32} $? ${LIBS} -o $@

build/32/xinput1_2.dll: xinput1_2/exports.def dumbxinputemu/dinput_input.32.o xinput1_2/xinput1_2.32.o
	mkdir -p build/32/
	${GCC32} --shared ${CFLAGS} ${INCLUDE_DIR32} ${LIB_DIR32} $? ${LIBS} -o $@

build/32/xinput1_3.dll: xinput1_3/exports.def dumbxinputemu/dinput_input.32.o xinput1_3/xinput1_3.32.o
	mkdir -p build/32/
	${GCC32} --shared ${CFLAGS} ${INCLUDE_DIR32} ${LIB_DIR32} $? ${LIBS} -o $@

build/32/xinput1_4.dll: xinput1_4/exports.def dumbxinputemu/dinput_input.32.o xinput1_4/xinput1_4.32.o
	mkdir -p build/32/
	${GCC32} --shared ${CFLAGS} ${INCLUDE_DIR32} ${LIB_DIR32} $? ${LIBS} -o $@

build/32/xinput9_1_0.dll: xinput9_1_0/exports.def dumbxinputemu/dinput_input.32.o xinput9_1_0/xinput9_1_0.32.o
	mkdir -p build/32/
	${GCC32} --shared ${CFLAGS} ${INCLUDE_DIR32} ${LIB_DIR32} $? ${LIBS} -o $@

build/32/dinput8.dll: dinput8/exports.def dinput8/dinput8.32.o
	mkdir -p build/32/
	${GCC32} --shared ${CFLAGS} ${INCLUDE_DIR32} ${LIB_DIR32} $^ -luuid -ldxguid -o $@

# ------ 64 bit
build/64/xinput1_1.dll: xinput1_1/exports.def dumbxinputemu/dinput_input.64.o xinput1_1/xinput1_1.64.o
	mkdir -p build/64/
	${GCC64} --shared ${CFLAGS} ${INCLUDE_DIR64} ${LIB_DIR64} $? ${LIBS} -o $@

build/64/xinput1_2.dll: xinput1_2/exports.def dumbxinputemu/dinput_input.64.o xinput1_2/xinput1_2.64.o
	mkdir -p build/64/
	${GCC64} --shared ${CFLAGS} ${INCLUDE_DIR64} ${LIB_DIR64} $? ${LIBS} -o $@

build/64/xinput1_3.dll: xinput1_3/exports.def dumbxinputemu/dinput_input.64.o xinput1_3/xinput1_3.64.o
	mkdir -p build/64/
	${GCC64} --shared ${CFLAGS} ${INCLUDE_DIR64} ${LIB_DIR64} $? ${LIBS} -o $@

build/64/xinput1_4.dll: xinput1_4/exports.def dumbxinputemu/dinput_input.64.o xinput1_4/xinput1_4.64.o
	mkdir -p build/64/
	${GCC64} --shared ${CFLAGS} ${INCLUDE_DIR64} ${LIB_DIR64} $? ${LIBS} -o $@

build/64/xinput9_1_0.dll: xinput9_1_0/exports.def dumbxinputemu/dinput_input.64.o xinput9_1_0/xinput9_1_0.64.o
	mkdir -p build/64/
	${GCC64} --shared ${CFLAGS} ${INCLUDE_DIR64} ${LIB_DIR64} $? ${LIBS} -o $@

build/64/dinput8.dll: dinput8/exports.def dinput8/dinput8.64.o
	mkdir -p build/64/
	${GCC64} --shared ${CFLAGS} ${INCLUDE_DIR64} ${LIB_DIR64} $^ -luuid -ldxguid -o $@

# ------ tools

build/32/gip_probe.exe: tools/gip_probe.c
	mkdir -p build/32/
	${GCC32} ${CFLAGS} -Wall ${INCLUDE_DIR32} $< -lruntimeobject -o $@

gip_probe: build/32/gip_probe.exe

build/64/hidapi.dll: hidapi-win/x64/hidapi.dll
	mkdir -p build/64/
	cp $< $@

build/64/proton_identity_test.exe: tests/proton_identity_test.c dumbxinputemu/dinput_input.c build/64/hidapi.dll
	mkdir -p build/64/
	${GCC64} ${CFLAGS} ${INCLUDE_DIR64} ${LIB_DIR64} $< ${LIBS} -lxinput -o $@

test-proton-identity: build/64/proton_identity_test.exe
	wine build/64/proton_identity_test.exe

build/64/wii_sdl_test.exe: tests/wii_sdl_test.c dumbxinputemu/dinput_input.c build/64/hidapi.dll
	mkdir -p build/64/
	${GCC64} ${CFLAGS} ${INCLUDE_DIR64} ${LIB_DIR64} $< ${LIBS} -lxinput -o $@

test-wii-sdl: build/64/wii_sdl_test.exe
	wine build/64/wii_sdl_test.exe

build/64/dinput8_block_test.exe: tests/dinput8_block_test.c build/64/dinput8.dll
	mkdir -p build/64/
	${GCC64} ${CFLAGS} ${INCLUDE_DIR64} ${LIB_DIR64} $< -luuid -ldxguid -o $@

test-dinput8: build/64/dinput8_block_test.exe
	wine build/64/dinput8_block_test.exe

clean:
	rm -f dumbxinputemu/*.o
	rm -f dinput8/*.o
	rm -f xinput1_1/*.o
	rm -f xinput1_2/*.o
	rm -f xinput1_3/*.o
	rm -f xinput1_4/*.o
	rm -f xinput9_1_0/*.o
	rm -f build/32/*
	rm -f build/64/*

build_normal:
	rm -rf build.zip
	cp input_config.ini build/32
	cp dlls/* build/32
	cp hidapi-win/x86/hidapi.dll build/32
	cp hidapi-win/x64/hidapi.dll build/64
	zip -r build.zip build/*

build_gh3:
	rm -rf build_gh3.zip
	cp input_config_gh3.ini build/32/input_config.ini
	zip -r build_gh3.zip build/32/* -j

32bit: build/32/xinput1_3.dll build/32/xinput1_4.dll build/32/xinput9_1_0.dll build/32/dinput8.dll

64bit: build/64/xinput1_3.dll build/64/xinput1_4.dll build/64/xinput9_1_0.dll build/64/dinput8.dll

all: clean \
	build/32/xinput1_1.dll build/32/xinput1_2.dll build/32/xinput1_3.dll \
	build/32/xinput1_4.dll build/32/xinput9_1_0.dll build/32/dinput8.dll \
	build/64/xinput1_1.dll build/64/xinput1_2.dll build/64/xinput1_3.dll \
	build/64/xinput1_4.dll build/64/xinput9_1_0.dll build/64/dinput8.dll \
	build_normal \
	build_gh3

run:
	cp input_config_debug.ini build/32/input_config.ini
	cd build/32; wine XinputGuitarTest.exe

fetch-test:
	wget https://github.com/spitfirex86/XinputGuitarTest/releases/download/v1.2/XinputGuitarTest.exe -O build/32/XinputGuitarTest.exe

debug: clean fetch-test all run