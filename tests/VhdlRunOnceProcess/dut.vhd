-- process begin S; wait; end process -- no sensitivity list, no other
-- wait: S runs once at time 0 and the process suspends for ever (LRM
-- 11.3), which is an initial block.  Any other wait keeps the always.
entity run_once is
  port (clk : in bit; q : out natural range 0 to 15; r : out integer;
        s, t, u : out bit);
end entity;
architecture a of run_once is
  procedure pause is
  begin
    wait for 1 ns;
  end procedure;
begin
  -- initial: its variables (with their initial values) on the block.
  main: process is
    variable n, count : natural := 0;
    variable x : integer := 3;
  begin
    n := 6;
    for i in 1 to n loop
      n := 3;
      count := count + 1;
      x := x * 2;
    end loop;
    q <= count;
    r <= x;
    wait;
  end process;

  -- always: the procedure it calls waits.
  calls: process is
  begin
    s <= '1';
    pause;
    wait;
  end process;

  -- always: a wait before the last one.
  timed: process is
  begin
    t <= '0';
    wait for 2 ns;
    t <= '1';
    wait;
  end process;

  -- always: a sensitivity list.
  sens: process (clk) is
  begin
    u <= clk;
  end process;
end architecture;
