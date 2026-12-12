-- An operator called as a function: "op"(a, b), and pkg."op"(a, b) with the
-- package (or library and package) it is declared in.
--   * pkg."+" names the operator the package declares: bound to that
--     function (user), as "+" is;
--   * otherwise (the predefined operators of an enumeration and of bit,
--     and numeric_std's, which no function body is bound for): the
--     operation the infix form a op b builds.
-- Proven against ghdl --synth (with std.standard."and"(b1, b2) written
-- b1 and b2: ghdl 6 raises an internal error on the call form).
package p is
  type st is (idle, fetch, rd, wr);
  function "+"(a, b : st) return st;
end package;
package body p is
  function "+"(a, b : st) return st is begin
    if a = idle then return b; else return a; end if;
  end function;
end package body;

library ieee; use ieee.std_logic_1164.all; use ieee.numeric_std.all; use work.p.all;
entity opcall is
  port (s, t : in work.p.st;
        x, y : in unsigned(3 downto 0);
        b1, b2 : in bit;
        eq, ne, lt, bnot, band : out bit;
        sum, neg : out unsigned(3 downto 0);
        user : out work.p.st);
end entity;
architecture a of opcall is
begin
  eq   <= '1' when work.p."="(s, t) else '0';
  ne   <= '1' when "/="(s, t) else '0';
  lt   <= '1' when "<"(x, y) else '0';
  bnot <= "not"(b1);
  band <= std.standard."and"(b1, b2);
  sum  <= ieee.numeric_std."+"(x, y);
  neg  <= "-"(x, y);
  user <= work.p."+"(s, t);
end architecture;
