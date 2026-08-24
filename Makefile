UK_ROOT ?= $(PWD)/.unikraft/unikraft
UK_LIBS ?= $(PWD)/.libs
LIBS := $(UK_LIBS)/lib-lwip:$(UK_LIBS)/lib-ena

.PHONY: all pre-patches

all: pre-patches
	@$(MAKE) -C $(UK_ROOT) A=$(PWD) L=$(LIBS)

pre-patches:
	@./scripts/apply_patches.sh

ifneq (,$(filter-out pre-patches,$(MAKECMDGOALS)))
$(filter-out pre-patches,$(MAKECMDGOALS)): pre-patches
	@$(MAKE) -C $(UK_ROOT) A=$(PWD) L=$(LIBS) $(filter-out pre-patches,$(MAKECMDGOALS))
endif
