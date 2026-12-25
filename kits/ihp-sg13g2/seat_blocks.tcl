set block [ord::get_db_block]
set dbu [$block getDbUnitsPerMicron]
set halo [expr {2 * $dbu}]
set row [lindex [$block getRows] 0]
set height [[$row getSite] getHeight]
set base [[$row getBBox] yMin]
set ground [expr {[$row getOrient] eq "R0" ? 0 : 1}]
set step [expr {round(0.42 * $dbu)}]
foreach inst [$block getInsts] {
  if { ![$inst isBlock] } { continue }
  lassign [$inst getLocation] x y
  set box [$inst getBBox]
  set tall [expr {[$box yMax] - [$box yMin]}]
  for {set k 0} {$k < 20} {incr k} {
    set dy [expr {($k % 2 ? 1 : -1) * (($k + 1) / 2) * $step}]
    set below [expr {int(floor(double($y + $dy - $halo - $base) / $height))}]
    set above [expr {int(ceil(double($y + $dy + $tall + $halo - $base) / $height))}]
    if { abs($below) % 2 == $ground && abs($above) % 2 == $ground } { break }
  }
  if { $k == 20 } { set dy 0 }
  set was [$inst getPlacementStatus]
  $inst setPlacementStatus PLACED
  $inst setLocation $x [expr {$y + $dy}]
  $inst setPlacementStatus $was
  puts "seated [$inst getName]: moved [expr {double($dy) / $dbu}] um"
}
cut_rows -halo_width_x 2 -halo_width_y 2
