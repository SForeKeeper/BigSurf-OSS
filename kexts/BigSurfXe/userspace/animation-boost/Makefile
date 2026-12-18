# Builds the Surface executable on the development Mac. DESTDIR also supports kit staging.
OUT ?= build
APP = $(DESTDIR)/Library/Application Support/BigSurf/AnimationBoost
DAEMONS = $(DESTDIR)/Library/LaunchDaemons
LABEL = org.bigsurf.animation-boost
BIN = $(OUT)/animation-boost

$(BIN): ActionPolicy.swift main.swift
	mkdir -p "$(OUT)"
	xcrun swiftc -O -target x86_64-apple-macos14.0 -module-cache-path "$(OUT)/modules" -o "$@" $^
	codesign --force --sign - --identifier $(LABEL) "$@"

.PHONY: install test
install: $(BIN)
	install -d "$(APP)" "$(DAEMONS)"
	install -m 755 "$(BIN)" "$(APP)/animation-boost"
	install -m 644 start.sh "$(APP)/start.sh"
	install -m 644 $(LABEL).plist "$(DAEMONS)/$(LABEL).plist"

test: ActionPolicy.swift tests/main.swift
	mkdir -p "$(OUT)"
	xcrun swiftc -module-cache-path "$(OUT)/modules" $^ -o "$(OUT)/policy-test"
	"$(OUT)/policy-test"
