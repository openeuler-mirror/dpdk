# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2025-2026 Huawei Technologies Co., Ltd

sources = [
    'hinic3_pmd_mml_cmd.c',
    'hinic3_pmd_mml_queue.c',
    'hinic3_pmd_mml_main.c',
    'hinic3_pmd_mml_lib.c',
    'hinic3_pmd_mml_ioctl.c',
    'hinic3_pmd_dbg.c'
]

deps += ['hash']

c_args = cflags
includes += include_directories('../')
includes += include_directories('../base/')
mml_lib = static_library('hinic3_mml', sources,
    dependencies: [static_rte_eal, static_rte_ethdev, static_rte_bus_pci, static_rte_hash],
    include_directories : includes,
    c_args: c_args)
mml_objs = mml_lib.extract_all_objects(recursive: false)