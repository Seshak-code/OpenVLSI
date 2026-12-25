source $::env(PLATFORM_DIR)/pdn.tcl
define_pdn_grid -name {blocks} -voltage_domains {CORE} -macro -cells {BLOCKS} -grid_over_boundary
add_pdn_connect -grid {blocks} -layers {Metal4 TopMetal1}
add_pdn_connect -grid {blocks} -layers {Metal5 TopMetal1}
