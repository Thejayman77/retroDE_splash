## Post-module script: generate HPS-first boot artifacts after Assembler
## Produces: merged SOF, split RBFs (hps.rbf + core.rbf), and HPS-first JIC
## Splash core — identical flow to all other retroDE cores

set module_name [lindex $quartus(args) 0]
set rev_name [lindex $quartus(args) 1]

if {$module_name != "quartus_asm" && $module_name != "compile"} {
    return
}

set sof_file "output_files/${rev_name}.sof"
set hps_sof_file "output_files/${rev_name}_hps.sof"
set hps_hex "../retroDE/software/u-boot/spl/u-boot-spl-dtb.hex"

if {![file exists $sof_file]} {
    post_message -type warning "SOF file not found: $sof_file"
    return
}
if {![file exists $hps_hex]} {
    post_message -type warning "HPS bootloader hex not found: $hps_hex"
    return
}

post_message -type info "Merging HPS bootloader into SOF..."
set pfg_cmd "quartus_pfg -c $sof_file $hps_sof_file -o hps_path=$hps_hex"
if {[catch {qexec $pfg_cmd} result]} {
    post_message -type error "HPS SOF merge failed: $result"
    return
}
post_message -type info "Created $hps_sof_file with HPS bootloader"

set rbf_base "output_files/${rev_name}.rbf"
post_message -type info "Generating HPS-first split RBFs..."
set rbf_cmd "quartus_pfg -c $sof_file $rbf_base -o hps_path=$hps_hex -o hps=on"
if {[catch {qexec $rbf_cmd} rbf_result]} {
    post_message -type error "Split RBF generation failed: $rbf_result"
} else {
    post_message -type info "Created output_files/${rev_name}.core.rbf and output_files/${rev_name}.hps.rbf"
}

set jic_file "output_files/${rev_name}_hps.jic"
post_message -type info "Generating HPS-first JIC for QSPI flash..."
set jic_cmd "quartus_pfg -c $sof_file $jic_file -o device=MT25QU128 -o flash_loader=A5EB013BB23BE4SCS -o mode=ASX4 -o hps_path=$hps_hex -o hps=on"
if {[catch {qexec $jic_cmd} jic_result]} {
    post_message -type error "JIC generation failed: $jic_result"
} else {
    post_message -type info "Created $jic_file for HPS-first QSPI programming"
}
