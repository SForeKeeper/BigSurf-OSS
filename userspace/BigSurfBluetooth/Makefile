# Build the USB transport and its foreground microphone probe into one directory.
OUT ?= ../../build/bt-usb-hfp
.PHONY: usb
usb:
	python3 -I ../../tools/build-be201-bluetooth-client.py --usb --output "$(abspath $(OUT))"
	$(MAKE) -C hfp OUT="$(abspath $(OUT))" all test
