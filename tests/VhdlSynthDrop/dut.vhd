library ieee; use ieee.std_logic_1164.all; use ieee.numeric_std.all; use std.textio.all;
entity dut is port (clk : in std_logic; a : in std_logic_vector(3 downto 0); q : out std_logic_vector(3 downto 0)); end;
architecture rtl of dut is
  type counter_t is protected
    procedure incr;
  end protected;
  type counter_t is protected body
    variable n : integer := 0;
    procedure incr is begin n := n + 1; end procedure;
  end protected body;
  shared variable cnt : counter_t;
  signal r : std_logic_vector(3 downto 0) := (others => '0');
  signal t : time := 0 ns;
  signal x : real := 0.0;
  signal osc : std_logic := '0';
  signal dly : std_logic_vector(3 downto 0);
  file f : text open write_mode is "out.txt";
begin
  process(clk)
    variable l : line;
  begin
    if rising_edge(clk) then
      r <= a after 1 ns;
      report "r=" & to_string(r) & " n=" & integer'image(to_integer(unsigned(a))) severity note;
      assert a /= "0111" report "seven" severity error;
      write(l, string'("hello")); writeline(f, l);
      x <= x + 1.0;
      t <= now;
      cnt.incr;
      if now > 10 ns then
        r <= (others => '0');
      end if;
    end if;
  end process;
  q <= r;
  osc <= not osc after 5 ns;  -- an oscillator: dropped
  dly <= a after 2 ns;        -- a delay: kept, ignored
  assert a /= "1111" report "all ones" severity failure;
  -- A protected-type variable of a PROCESS is not shared: kept.
  -- An access object is dropped, with every statement that selects into it.
  owned : process(clk)
    variable own : counter_t;
    type string_acc is access string;
    variable sp : string_acc := new string'("hello");
  begin
    if rising_edge(clk) then
      own.incr;
      assert sp(1) = 'h';
      sp(2) := 'a';
    end if;
  end process;
  stim : process begin
    wait for 10 ns;
    wait;
  end process;
end;
