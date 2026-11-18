# Two programs. No C++, no CMake. agenthost does not
# link a ruleset and does not link SBCL.
CC := cc
CFLAGS := -std=c11 -D_GNU_SOURCE -Wall -Wextra -Werror -pthread
INCLUDES := -Iinclude -Iagenthost -Iagentworker -Irulesets/ruleset5 -Irulesets/ruleset6 -I../protocol
MYSQL_CFLAGS := $(shell pkg-config --cflags libmariadb)
MYSQL_LIBS := $(shell pkg-config --libs libmariadb)

SBCL_PREFIX := $(abspath .local/sbcl)
SBCL_BIN := $(SBCL_PREFIX)/bin/sbcl
SBCL_HOME_DIR := $(SBCL_PREFIX)/lib/sbcl
SBCL_OBJECT := $(SBCL_PREFIX)/lib/sbcl.o

DEFS := \
	-DAGENT_SBCL_HOME=\"$(SBCL_HOME_DIR)\" \
	-DAGENT_LISP_CORE_DEFAULT=\"$(abspath build/agent.core)\" \
	-DAGENT_LISP_WORKER_DEFAULT=\"$(abspath build/agentworker)\"

EXPORTS := \
	-Wl,--export-dynamic \
	-Wl,--export-dynamic-symbol=agent_map_copy \
	-Wl,--export-dynamic-symbol=agent_view_objects \
	-Wl,--export-dynamic-symbol=agent_self \
	-Wl,--export-dynamic-symbol=agent_view_cargo \
	-Wl,--export-dynamic-symbol=agent_command_move_to \
	-Wl,--export-dynamic-symbol=agent_command_move_to_token \
	-Wl,--export-dynamic-symbol=agent_command_harvest \
	-Wl,--export-dynamic-symbol=agent_command_harvest_token \
	-Wl,--export-dynamic-symbol=agent_command_deposit \
	-Wl,--export-dynamic-symbol=agent_command_deposit_token \
	-Wl,--export-dynamic-symbol=agent_echo_take \
	-Wl,--export-dynamic-symbol=agent_view_versions \
	-Wl,--export-dynamic-symbol=agent_view_clock \
	-Wl,--export-dynamic-symbol=agent_command_capability_actor \
	-Wl,--export-dynamic-symbol=agent_log \
	-Wl,--export-dynamic-symbol=agent_log_narrate \
	-Wl,--export-dynamic-symbol=agent_log_error \
	-Wl,--export-dynamic-symbol=agent_script_path \
	-Wl,--export-dynamic-symbol=agent_map_copy_slot \
	-Wl,--export-dynamic-symbol=agent_view_objects_slot \
	-Wl,--export-dynamic-symbol=agent_view_cargo_slot \
	-Wl,--export-dynamic-symbol=agent_roster_count_slot \
	-Wl,--export-dynamic-symbol=agent_roster_at_slot \
	-Wl,--export-dynamic-symbol=agent_self_actor_slot \
	-Wl,--export-dynamic-symbol=agent_command_move_to_token_slot \
	-Wl,--export-dynamic-symbol=agent_command_harvest_token_slot \
	-Wl,--export-dynamic-symbol=agent_command_deposit_token_slot \
	-Wl,--export-dynamic-symbol=agent_command_capability_actor_slot \
	-Wl,--export-dynamic-symbol=agent_echo_take_slot \
	-Wl,--export-dynamic-symbol=agent_view_versions_slot \
	-Wl,--export-dynamic-symbol=agent_view_clock_slot \
	-Wl,--export-dynamic-symbol=agent_load_slot \
	-Wl,--export-dynamic-symbol=agent_load_caste \
	-Wl,--export-dynamic-symbol=agent_load_identity \
	-Wl,--export-dynamic-symbol=agent_take_clear \
	-Wl,--export-dynamic-symbol=agent_pin_self \
	-Wl,--export-dynamic-symbol=agent_acquire_target \
	-Wl,--export-dynamic-symbol=agent_find_nearest \
	-Wl,--export-dynamic-symbol=agent_find_nearest_slot \
	-Wl,--export-dynamic-symbol=agent_belief_forget_slot \
	-Wl,--export-dynamic-symbol=agent_inspect \
	-Wl,--export-dynamic-symbol=agent_inspect_slot \
	-Wl,--export-dynamic-symbol=agent_desire_bind \
	-Wl,--export-dynamic-symbol=agent_inspect_request_bind \
	-Wl,--export-dynamic-symbol=agent_serve_loop \
	-Wl,--export-dynamic-symbol=agent_lisp_pool_start_impl \
	-Wl,--export-dynamic-symbol=agent_lisp_post_task_impl \
	-Wl,--export-dynamic-symbol=agent_lisp_poll_reply_impl \
	-Wl,--export-dynamic-symbol=agent_lisp_pool_stop_impl \
	-Wl,--export-dynamic-symbol=agent_lisp_gc_sample_impl \
	-Wl,--export-dynamic-symbol=agent_lisp_handle_start_impl \
	-Wl,--export-dynamic-symbol=agent_lisp_enter_impl

WORKER_OBJS := \
	build/lisp_worker.o \
	build/lisp_runtime.o \
	build/login.o \
	build/map.o \
	build/command.o \
	build/log.o \
	build/script.o \
	build/slot.o \
	build/belief.o \
	build/belief_use.o \
	build/lisp_plane.o \
	build/log_line.o \
	build/desire.o

.PHONY: all clean ring-test ruleset-test ruleset6-step-test slice fasl lisp-install route-test belief-test delta-test

all: build/agenthost build/libruleset5.a build/agentworker build/agent.core build/view_fixture

build:
	mkdir -p build

build/lisp_plane.o: agenthost/lisp_plane.c include/lisp_plane.h agenthost/lisp_plane_internal.h | build
	$(CC) $(CFLAGS) $(INCLUDES) $(DEFS) -c -o $@ agenthost/lisp_plane.c

build/agenthost.o: agenthost/agenthost.c include/lisp_plane.h | build
	$(CC) $(CFLAGS) $(INCLUDES) $(MYSQL_CFLAGS) $(DEFS) -c -o $@ agenthost/agenthost.c

build/log_line.o: log_line.c include/log_line.h | build
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ log_line.c

build/agenthost: build/agenthost.o build/lisp_plane.o build/log_line.o
	$(CC) $(CFLAGS) -o $@ build/agenthost.o build/lisp_plane.o build/log_line.o $(MYSQL_LIBS)

build/ruleset5.o: rulesets/ruleset5/ruleset5.c rulesets/ruleset5/ruleset5.h rulesets/ruleset5/ruleset_contract.h | build
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ rulesets/ruleset5/ruleset5.c

build/libruleset5.a: build/ruleset5.o
	ar rcs $@ build/ruleset5.o

build/ruleset6.o: rulesets/ruleset6/ruleset6.c rulesets/ruleset6/ruleset6.h rulesets/ruleset6/ruleset_contract.h | build
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ rulesets/ruleset6/ruleset6.c

build/libruleset6.a: build/ruleset6.o
	ar rcs $@ build/ruleset6.o

build/lisp_worker.o: agentworker/lisp_worker.c | build
	$(CC) $(CFLAGS) $(INCLUDES) $(DEFS) -c -o $@ agentworker/lisp_worker.c

build/lisp_runtime.o: agentworker/lisp_runtime.c | build
	$(CC) $(CFLAGS) $(INCLUDES) $(DEFS) -c -o $@ agentworker/lisp_runtime.c

build/login.o: agentworker/login.c agentworker/layer.h | build
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ agentworker/login.c

build/map.o: agentworker/map.c agentworker/layer.h rulesets/ruleset5/ruleset5.h rulesets/ruleset6/ruleset6.h | build
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ agentworker/map.c

build/command.o: agentworker/command.c agentworker/layer.h rulesets/ruleset5/ruleset_contract.h | build
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ agentworker/command.c

build/log.o: agentworker/log.c agentworker/layer.h | build
	$(CC) $(CFLAGS) $(INCLUDES) $(MYSQL_CFLAGS) -c -o $@ agentworker/log.c

build/script.o: agentworker/script.c agentworker/layer.h | build
	$(CC) $(CFLAGS) $(INCLUDES) $(MYSQL_CFLAGS) -c -o $@ agentworker/script.c

build/slot.o: agentworker/slot.c agentworker/layer.h | build
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ agentworker/slot.c

build/belief.o: agentworker/belief.c agentworker/belief.h | build
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ agentworker/belief.c

build/belief_use.o: agentworker/belief_use.c agentworker/belief.h include/agent.h agentworker/layer.h | build
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ agentworker/belief_use.c

build/desire.o: agentworker/desire.c agentworker/desire.h include/agent.h agentworker/layer.h | build
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ agentworker/desire.c

build/desire_test: fixture/desire_test.c agentworker/desire.c agentworker/desire.h include/agent.h | build
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ fixture/desire_test.c agentworker/desire.c

build/sbcl-nomain.o: | build
	@if [ ! -f "$(SBCL_OBJECT)" ]; then \
		echo "Linkable SBCL runtime not found under $(SBCL_PREFIX)."; \
		echo "From the repo root, run:  ./sbcl/scripts/build-sbcl-runtime.sh"; \
		exit 1; \
	fi
	objcopy --redefine-sym main=sbcl_runtime_main $(SBCL_OBJECT) $@

build/agent.core: lisp/image.lisp | build
	@if [ ! -x "$(SBCL_BIN)" ]; then \
		echo "Linkable SBCL runtime not found under $(SBCL_PREFIX)."; \
		echo "From the repo root, run:  ./sbcl/scripts/build-sbcl-runtime.sh"; \
		exit 1; \
	fi
	SBCL_HOME=$(SBCL_HOME_DIR) $(SBCL_BIN) \
		--noinform --disable-debugger --no-userinit --no-sysinit \
		--load lisp/image.lisp \
		--eval '(agent-lisp:save-image "build/agent.core")'

build/agentworker: $(WORKER_OBJS) build/sbcl-nomain.o build/agent.core build/libruleset5.a build/libruleset6.a
	$(CC) $(CFLAGS) -o $@ $(WORKER_OBJS) build/sbcl-nomain.o build/libruleset5.a build/libruleset6.a \
		$(MYSQL_LIBS) -ldl -lm $(EXPORTS)

build/view_fixture.o: fixture/view_fixture.c | build
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ fixture/view_fixture.c

build/view_fixture: build/view_fixture.o
	$(CC) $(CFLAGS) -o $@ build/view_fixture.o

build/ring_test.o: fixture/ring_test.c include/lisp_plane.h | build
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ fixture/ring_test.c

build/ring_test: build/ring_test.o build/lisp_plane.o build/log_line.o
	$(CC) $(CFLAGS) -o $@ build/ring_test.o build/lisp_plane.o build/log_line.o

build/ruleset_test.o: fixture/ruleset_test.c rulesets/ruleset5/ruleset5.h | build
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ fixture/ruleset_test.c

build/ruleset_test: build/ruleset_test.o build/libruleset5.a
	$(CC) $(CFLAGS) -o $@ build/ruleset_test.o build/libruleset5.a

build/delta_test.o: fixture/delta_test.c agentworker/layer.h | build
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ fixture/delta_test.c

build/delta_test: build/delta_test.o build/map.o build/slot.o build/log_line.o build/libruleset5.a build/libruleset6.a
	$(CC) $(CFLAGS) -o $@ build/delta_test.o build/map.o build/slot.o build/log_line.o build/libruleset5.a build/libruleset6.a

ring-test: build/ring_test
	./build/ring_test

ruleset-test: build/ruleset_test
	./build/ruleset_test

build/ruleset6_step_test.o: fixture/ruleset6_step_test.c rulesets/ruleset6/ruleset6.h | build
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ fixture/ruleset6_step_test.c

build/ruleset6_step_test: build/ruleset6_step_test.o build/libruleset6.a
	$(CC) $(CFLAGS) -o $@ build/ruleset6_step_test.o build/libruleset6.a

ruleset6-step-test: build/ruleset6_step_test
	./build/ruleset6_step_test

slice: build/agenthost build/agentworker build/view_fixture build/agent.core lisp/scripts/harvest.fasl
	./fixture/slice.sh

# SCRIPT is the file name under lisp/scripts, without a suffix.
# make fasl SCRIPT=harvest writes lisp/scripts/harvest.fasl.
fasl:
	@test -n "$(SCRIPT)" || { echo "usage: make fasl SCRIPT=<name>"; exit 1; }
	@printf '%s\n' "$(SCRIPT)" | grep -Eq '^[A-Za-z][A-Za-z0-9_-]*$$' || { echo "usage: make fasl SCRIPT=<name>"; exit 1; }
	@$(MAKE) lisp/scripts/$(SCRIPT).fasl

lisp/scripts/%.fasl: lisp/scripts/%.lisp lisp/scripts/compile-script.lisp
	SBCL_HOME=$(SBCL_HOME_DIR) $(SBCL_BIN) \
		--noinform --disable-debugger --no-userinit --no-sysinit \
		--non-interactive --load lisp/scripts/compile-script.lisp \
		--eval '(agent-lisp:compile-script "$*")'

# GAME is one directory under /home/gamed. Copies the source and the fasl
# into that game's agent scripts directory, under the script name.
lisp-install:
	@test -n "$(SCRIPT)" && test -n "$(GAME)" || { echo "usage: make lisp-install SCRIPT=<name> GAME=<gamename>"; exit 1; }
	@printf '%s\n' "$(SCRIPT)" | grep -Eq '^[A-Za-z][A-Za-z0-9_-]*$$' || { echo "usage: make lisp-install SCRIPT=<name> GAME=<gamename>"; exit 1; }
	@printf '%s\n' "$(GAME)" | grep -Eq '^[A-Za-z][A-Za-z0-9_-]*$$' || { echo "usage: make lisp-install SCRIPT=<name> GAME=<gamename>"; exit 1; }
	@$(MAKE) lisp/scripts/$(SCRIPT).fasl
	cp lisp/scripts/$(SCRIPT).lisp lisp/scripts/$(SCRIPT).fasl \
		/home/gamed/$(GAME)/agent/scripts/

delta-test: build/delta_test
	./build/delta_test

build/belief_test.o: fixture/belief_test.c agentworker/belief.h include/agent.h agentworker/layer.h | build
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ fixture/belief_test.c

build/belief_test: build/belief_test.o build/belief.o build/belief_use.o build/map.o build/slot.o build/log_line.o build/libruleset5.a build/libruleset6.a
	$(CC) $(CFLAGS) -o $@ build/belief_test.o build/belief.o build/belief_use.o build/map.o build/slot.o build/log_line.o build/libruleset5.a build/libruleset6.a

belief-test: build/belief_test
	./build/belief_test

build/route_test.o: fixture/route_test.c agentworker/layer.h include/agent.h | build
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ fixture/route_test.c

build/route_test: build/route_test.o build/command.o build/map.o build/slot.o build/log_line.o build/libruleset5.a build/libruleset6.a
	$(CC) $(CFLAGS) -o $@ build/route_test.o build/command.o build/map.o build/slot.o build/log_line.o build/libruleset5.a build/libruleset6.a

route-test: build/route_test
	./build/route_test

clean:
	rm -rf build
