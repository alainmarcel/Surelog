# VHDL-2019 support (Alpha)

Surelog reads VHDL (IEEE 1076-2019) and mixed VHDL / SystemVerilog designs
and lowers them into the same UHDM model as SystemVerilog, so a tool that
reads UHDM through VPI reads a VHDL design without a VHDL front-end of its
own.

**Status: Alpha, in active development.** The grammar covers VHDL-2019. The
UHDM lowering covers the synthesizable core of the language; the constructs
it does not lower yet are reported as errors (`UH0700` unsupported
expression, `UH0701` unsupported statement, `UH0705` unsupported data type),
never silently dropped. The open gaps are tracked as
[issues titled `VHDL: ...`](https://github.com/chipsalliance/Surelog/issues?q=is%3Aissue+is%3Aopen+VHDL+in%3Atitle).

## Usage

A file with the extension `.vhd` or `.vhdl` is VHDL; every other source is
SystemVerilog. Both can be given on one command line:

```bash
surelog -parse -elabuhdm pkg.vhd counter.vhd top.vhd            # VHDL only
surelog -parse -elabuhdm pkg.vhd vreg.vhd top.sv                # SV instantiates VHDL
surelog -parse -elabuhdm sv_lib.sv vtop.vhd                     # VHDL instantiates SV
surelog -parse -elabuhdm -top neorv32_top rtl/core/*.vhd        # choose the top
```

* **Order.** Design units are found across all files before anything is
  built, so the files need not be given in dependency order.
* **Top.** `-top <entity>` selects the top; without it, every entity nothing
  instantiates is a top.
* **Libraries.** Sources are analyzed into `work` unless a library map
  assigns them elsewhere: `-map lib.map` with lines such as
  `library ieee ieee/*.vhd;`. A package is looked up in the library its
  `use` clause names, so `ieee.numeric_std` and `work.numeric_std` are
  different packages.
* **`--work=<lib>`** (as in GHDL) analyzes the VHDL files that follow it on
  the command line into `<lib>`, up to the next `--work`. An entity of
  library `<lib>` is the UHDM definition `<lib>@<entity>`, so two libraries
  can each declare an entity of one name: `entity lib.e` designates the one
  of `lib`, and `work` in a unit of `lib` designates `lib`.
* **Separate compilation.** `-sepcomp` records each VHDL file with its
  library and the `-vhdlcond` identifiers of the step, and `-link` analyzes
  them again into the same libraries and elaborates the whole design.
* **Library cells.** `-v cell.vhd` and `-y <dir> +libext+.vhd` (which reads
  `<dir>/<name>.vhd` when it declares entity `<name>`) supply entities that
  are bound where instantiated and are never implicit tops.

Every VHDL-specific command-line option, and the ones that do not apply to
VHDL, are listed in the README's *VHDL COMMAND LINE* section.
* **Conditional analysis** (LRM 24.2). `` `if `` / `` `elsif `` / `` `else ``
  / `` `end `` select the text analyzed; `` `warning "msg" `` and
  `` `error "msg" `` in that text report `PA0216` / `PA0217`, and an
  `` `error `` fails the analysis of its file. The standard identifiers are
  `VHDL_VERSION` = `"2019"`, `TOOL_TYPE` = `"SYNTHESIS"`, `TOOL_VENDOR` =
  `"chipsalliance"`, `TOOL_NAME` = `"Surelog"`, `TOOL_EDITION` = `""` and
  `TOOL_VERSION` = the `surelog --version` number. `-vhdlcond NAME=VALUE`
  (repeatable, the name in any case) defines one more or overrides a
  standard one: `-vhdlcond TOOL_TYPE=SIMULATION` reads the simulation
  branches.

## The IEEE library

The build compiles the IEEE packages once into
`<bin>/pkg/ieee/ieee.uhdm` (the `PrecompileIEEE` target, installed like the
precompiled UVM library). A design that says `use ieee.numeric_std.all;`
without supplying the package's source gets it from there, and only the
packages the design uses are written to its database.

* Included: `std_logic_1164`, `numeric_std`, `numeric_bit`,
  `numeric_std_unsigned`, `numeric_bit_unsigned`, `math_real`,
  `math_complex`, `std_logic_textio` (empty since VHDL-2008) (the IEEE
  open-source files, Apache-2.0, in `third_party/IEEE`).
* The Synopsys packages `std_logic_arith`, `std_logic_unsigned`,
  `std_logic_signed` and `std_logic_misc`, compiled into `ieee` as every
  tool does (`third_party/IEEE/synopsys`, redistributable under Synopsys's
  notice).  No option is needed, as in nvc; GHDL asks for `-fsynopsys`.
  Their operators are lowered to operations like the IEEE ones: under
  `use ieee.std_logic_signed.all` a `std_logic_vector` operand of `+`, `-`,
  `*`, `abs` or a relational operator is converted to `signed`, and
  `std_logic_arith`'s `SIGNED` / `UNSIGNED` are the predefined `signed` /
  `unsigned`.  Their functions (`conv_integer`, `ext`, `sxt`, ...) are
  bound to their bodies.
* Not included yet: `fixed_pkg`, `float_pkg` and `std.textio`.
* `std_ulogic`, `std_logic`, `std_logic_vector`, `signed` and `unsigned` are
  predefined logic types, with or without the cache.
* Sources given on the command line win over the precompiled package of the
  same library and name. `-noprecompiledcache` turns the cache off; calls to
  IEEE subprograms are then left unbound.

## How VHDL appears in UHDM

| VHDL | UHDM |
|---|---|
| entity + architecture | `module_inst` (`vpiArchitectureName`, `vpiLanguage` = VHDL) |
| generic | `parameter` + `param_assign` |
| port | `port` + `logic_net` |
| signal / variable / constant | `logic_net` / variable / `parameter` |
| package | `package` named `<library>@<name>` |
| function / procedure | `function` / `task`, overloads bound by signature |
| process | `always`, with the sensitivity list as its event control |
| concurrent / conditional / selected assignment | `cont_assign` |
| `for` / `if` / `case` generate | `gen_scope_array` + `gen_scope`, elaborated per instance |
| component / entity instantiation | `module_inst` with `port` high connections |
| enumeration, record, array types | `enum_typespec`, `struct_typespec`, `array_typespec` / packed ranges |
| type conversion `unsigned(x)` | `vpiCastOp` operation |

Two things a reader of the database should know:

* A clocked process keeps its VHDL shape: `process(clk) ... if
  rising_edge(clk)` is an `always @(clk)` whose body tests a call to
  `rising_edge`, not an `always @(posedge clk)`.
* A call to an IEEE subprogram is bound to the real body from the IEEE
  library (`ieee@numeric_std.resize`). A synthesis reader will usually want
  to recognize those by name rather than inline them.

## Mixed-language designs

A SystemVerilog module can instantiate a VHDL entity and a VHDL
architecture can instantiate a SystemVerilog module (or UDP), by name, with
generics / parameters and ports mapped by name or by position. The bound
instance appears in the elaborated tree under its parent like any other.

A VHDL design unit can also `use` a SystemVerilog package of the design
(`use work.pkg.all;`, as Questa's `-mixedsvvh` allows): its parameters,
types and subprograms are visible as those of a VHDL package.

## Not supported yet

Each of these is reported at the construct and tracked by an issue:

* PSL, external names, `force` / `release`, mode views.
* Protected types, access types and allocators, file objects and `std.textio`.
* Generic packages and subprograms and their instantiation (hence
  `fixed_pkg` / `float_pkg`).
* Physical types and time, `block` statements, configurations.
* An attribute name as a range or subtype (`x'range`, `x'subtype`), element
  constraints (`matrix(0 to 3)(7 downto 0)`), individual association of a
  sliced formal, aliases of non-objects.

Simulation-only constructs (`wait`, `after`, assertions with reports) are
parsed; they are outside what the lowering targets first.

## Tests

* Unit tests: `src/DesignCompile/VhdlUhdmBuilder_test.cpp`.
* Regression designs: `tests/VhdlDesign`, `tests/VhdlMixed`,
  `tests/VhdlInstantiatesSv`, `tests/VhdlPackageSameNameCall`.
* Third-party corpora under `third_party/tests`: `Neorv32` (a RISC-V SoC),
  `GhdlSynth`, `GhdlGna`, `GhdlVests`, `GhdlSanity`, `NvcRegress`,
  `NvcUnit`, `IeeeVhdlPackages`, `VhdlCompliance` (about 11,700 files). Their
  reference logs record the errors still reported, so a fix shows up as a
  drop in a test's error count.
* End to end: [uhdm2rtlil](https://github.com/chipsalliance/uhdm2rtlil)
  reads every one of those cases into Yosys (`test/VHDL`) and proves its own
  VHDL tests against GHDL's synthesis.
