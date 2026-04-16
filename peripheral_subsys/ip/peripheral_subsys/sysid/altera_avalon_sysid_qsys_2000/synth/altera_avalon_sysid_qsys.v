// (C) 2001-2025 Altera Corporation. All rights reserved.
// Your use of Altera Corporation's design tools, logic functions and other 
// software and tools, and its AMPP partner logic functions, and any output 
// files from any of the foregoing (including device programming or simulation 
// files), and any associated documentation or information are expressly subject 
// to the terms and conditions of the Altera Program License Subscription 
// Agreement, Altera IP License Agreement, or other applicable 
// license agreement, including, without limitation, that your use is for the 
// sole purpose of programming logic devices manufactured by Altera and sold by 
// Altera or its authorized distributors.  Please refer to the applicable 
// agreement for further details.


// synthesis translate_off
`timescale 1ns / 1ps
// synthesis translate_on

// turn off superfluous verilog processor warnings 
// altera message_level Level1 
// altera message_off 10034 10035 10036 10037 10230 10240 10030 

module altera_avalon_sysid_qsys #(
    parameter USE_MANUAL_ID = 1,
    parameter MANUAL_ID = 1,
    parameter HASH_ID = 1,
    parameter TIMESTAMP = 1
)(
    // inputs:
     address,
     clock,
     reset_n,
    
    // outputs:
     readdata
)
;

  output  [ 31: 0] readdata;
  input            address;
  input            clock;
  input            reset_n;

  wire    [ 31: 0] readdata /* synthesis keep */;
  
  //control_slave, which is an e_avalon_slave
  assign readdata = address ? TIMESTAMP : ( USE_MANUAL_ID ? MANUAL_ID : HASH_ID );

endmodule
`ifdef QUESTA_INTEL_OEM
`pragma questa_oem_00 "GDLvJHtRI7IWPaOyWjqRT/6KR7eLUFBduIZVq8U3qE9Qf2Bvt5B+H6CRpJoaFA6ftQgbpz45r9+WfzXD8ZlyUTAD09EsfK0uw91HmfUyntMU6No6nSQEmtr9G0jI8ravyTjeHsch6gwEVdmXvOOfUk59fTGLMcE4InvcBEiQk4MsxFFDRXtEOhEISSlHSPD4hS+0r08yJ4S+q2ZNad+vGgXTZBqO1nzqL+YiFlra5Tr++1A0s2kE/PzxL2X8DvN21M9jv1FA1xpfmTycb/rsaOh+GkWd6XEtBktKsdjloI6CDqLYcg73Mz0NOxp6yPTgBQ3G9RrI/JM5XWmLqVuuW75vk7Sp6Oknz3a0vsoNduh1/4lJF3l87pfVd5GwabrVd9nkvD9sSw0lM4tY8jjWvCyEFOA+uGGcd/5Dm7MMDYAXZwV8M9i/4vnOkyEO8MRH2XuQEmKi5KsRSZZ7BTHFWkikXGIwRTMyJjsszKE3UTQzmz6TdO+sm3noeFZrZsirWwc0jmKOMMocBZ/xKNDu8Sjuak0XnbRo46QUF8ZsrLQ+rLsZtfVrCXIDmhUC9SkJBRvRpejuzGRUELT20IxFKl+Z+H8uiFt+UsxagWCkyYVH5PVdGc4gUhDi0E1faGk9SO0/UWx+rxkcmbv3abB0srWaRwrF9cZF9hD8URcsc7fGJb263XE3WT5Cb61YKVdMm3P3fE2IqJKnFkhg8zY/ifdMUz9J9VTuBD4wGUP2pH3QmhXdPghD0wm7tvNKAl4KHEE5x3edzITuuGUKjjGlbdV2HxYOjOkn92xUk49m+m8dKOPpTrKgwSqliSb4YIJggUp3gmCBke4XfL1bfFX38zOIs619gZ1J6foOVUT8uWk7e6Mwk6KFBb0B5LVOMmo1oLaVETudhp2jGLlQeVQRszeauSMB24JfFxdXLFgaMCDPNezkjv2/0VYc6JqgleTnopGjVtmdylv+23kmWgq9ye7IHOcwAP6WgZnE2pNiWfAPIcOYg4fT1kTWbTqQWuy8"
`endif