# SPDX-FileCopyrightText: 2026 ETH Zurich, University of Bologna and EssilorLuxottica SAS
#
# SPDX-License-Identifier: Apache-2.0
#
# Authors: Germain Haugou (germain.haugou@gmail.com)
GVSOC_ROOT ?= ../../../..
TARGET = test
CASE ?= heating
TARGET := $(TARGET):case=$(CASE)

# The thermal model is only active when power modeling is enabled
ifdef EXTERNAL
WORKDIR ?= $(CURDIR)/build/work/external
runner_args += --power-hook-executable=$(CURDIR)/mock_hook.py \
               --power-hook-config=$(CURDIR)/mock_config.json \
               --power-hook-interval-ps=1000000
else
runner_args += --power
endif

include $(GVSOC_CORE)/tests/common.mk
