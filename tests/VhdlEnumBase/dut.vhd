-- A VHDL enumeration is encoded on the fewest bits that number its
-- literals: st (5 literals) on 3 bits, two (2 literals) on 1 bit, the way
-- GHDL synthesizes them.  The enum_typespec carries that encoding as its
-- base typespec, logic [w-1:0]; std_logic keeps its own shape.  read_uhdm
-- on this design is proven equivalent to `ghdl --synth`.
package p is
  type st is (s0, s1, s2, s3, s4);
  type two is (a, b);
end package;

library ieee;
use ieee.std_logic_1164.all;
use work.p.all;

entity enum_base is
  port (i : in st; o : out st; k : out two; l : in std_logic; m : out std_logic);
end entity;

architecture rtl of enum_base is
begin
  with i select o <= s1 when s0, s2 when s1, s3 when s2, s4 when s3, s0 when others;
  k <= a when l = '1' else b;
  m <= '1' when i = s2 else l;
end architecture;
