`timescale 1ns/1ps
// The RV32I core as the flow built it: a 25 MHz clock and reset in, the firmware's UART bytes out
module tb;
  reg clk = 0, reset = 1;
  wire [7:0] d;
  wire valid, halted;
  soc_core dut (.clk(clk), .reset(reset), .uart_data(d), .uart_valid(valid), .halted(halted));
  always #20 clk = ~clk;
  reg [8*16-1:0] got = 0;
  integer n = 0, cycles = 0;
  initial #100 reset = 0;
  always @(posedge clk) begin
    if (valid) begin got = {got[8*15-1:0], d}; n = n + 1; $write("%c", d); end
    cycles = cycles + 1;
    if (halted && !reset) begin
      if (n == 14 && got[8*14-1:0] == "Hello, world!\n") $display("\nPASS: Hello, world! after %0d cycles", cycles);
      else $display("\nFAIL: %0d bytes before the halt", n);
      $finish;
    end
    if (cycles > 5000) begin $display("FAIL: no halt in 5000 cycles"); $finish; end
  end
endmodule
