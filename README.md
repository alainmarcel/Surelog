# Surelog

Mixed HDL (SV-2023, VHDL-2019) Pre-processor, Parser, Elaborator, UHDM Compiler. UHDM C++/Python APIs. 

## Goal
This project aims at providing a complete SystemVerilog/VHDL front-end: a preprocessor, a parser, an elaborator for both design and testbench. We are aiming at supporting all open-source cores.
* Language coverage:
   * Simulation (design and testbench): IEEE 1800-2017.
   * Synthesis: the synthesizable subset of IEEE 1800-2023, including the constructs new in 2023 (soft packed unions, tolerance ranges in `inside`).
   * **VHDL-2019 (Alpha, work in progress)**: VHDL and mixed VHDL / SystemVerilog designs are lowered into the same UHDM model, with a precompiled IEEE library (`std_logic_1164`, `numeric_std`, ...). The synthesizable core is covered; what is not is reported as an error. See [docs/VHDL.md](docs/VHDL.md) for usage, the UHDM mapping and the open gaps.

## Supported core IP

The following open-source cores and IP libraries are read by Surelog and
swept every other day through the Surelog -> UHDM -> Yosys flow of
[uhdm2rtlil](https://github.com/chipsalliance/uhdm2rtlil): upstream RTL
imported verbatim, each netlist checked by formal equivalence against
`read_slang`, by an opt-check for dropped drivers, and by Verilator
co-simulation against the RTL.  Per-design results, scopes and commits are in
[uhdm2rtlil's docs/supported_ip.md](https://github.com/chipsalliance/uhdm2rtlil/blob/main/docs/supported_ip.md).

- RISC-V cores: [Ibex](https://github.com/lowRISC/ibex), [rp32](https://github.com/jeras/rp32), [Syntacore SCR1](https://github.com/syntacore/scr1), [VeeR EH1](https://github.com/chipsalliance/Cores-VeeR-EH1), [VeeR EL2](https://github.com/chipsalliance/Cores-VeeR-EL2), [RSD](https://github.com/rsd-devel/rsd), [BlackParrot](https://github.com/black-parrot/black-parrot), [Ariane CVA6](https://github.com/openhwgroup/cva6) (four configurations), [XiangShan core](https://github.com/OpenXiangShan/XiangShan) (Chisel-generated), [CVE2](https://github.com/openhwgroup/cve2), [CV32E40P](https://github.com/openhwfoundation/cv32e40p), [CV32E40X](https://github.com/openhwfoundation/cv32e40x), [CV32E40S](https://github.com/openhwfoundation/cv32e40s), [CV32E41P](https://github.com/openhwfoundation/cv32e41p), [CORE-V MCU](https://github.com/openhwfoundation/core-v-mcu), [CORE-V Wally](https://github.com/openhwgroup/cvw), [OpenC910](https://github.com/XUANTIE-RV/openc910), [OpenE906](https://github.com/XUANTIE-RV/opene906), [BOOM](https://github.com/riscv-boom/riscv-boom), [Rocket Chip](https://github.com/chipsalliance/rocket-chip), [OpenPiton](https://github.com/PrincetonUniversity/openpiton), [biRISC-V](https://github.com/ultraembedded/biriscv), [ZipCPU](https://github.com/ZipCPU/zipcpu), [Hazard3](https://github.com/Wren6991/Hazard3), [SERV](https://github.com/olofk/serv), [VexRiscv](https://github.com/SpinalHDL/VexRiscv), [NaxRiscv](https://github.com/SpinalHDL/NaxRiscv), [LiteX](https://github.com/enjoy-digital/litex)
- Other CPUs and SoCs: [fx68k](https://github.com/ijor/fx68k) (Motorola 68000), [Caliptra](https://github.com/chipsalliance/caliptra-rtl) and [caliptra-ss](https://github.com/chipsalliance/caliptra-ss), [Pavona](https://github.com/pavona/pavona) (27 IPs + 2 full chips)
- IP libraries: [OpenTitan](https://github.com/lowRISC/opentitan) (OTBN, the 44 other IP blocks and the Earlgrey chip top), [RgGen](https://github.com/rggen/rggen-sv-rtl), [TNoC](https://github.com/taichi-ishitani/tnoc), [PULP AXI](https://github.com/pulp-platform/axi) and [common_cells](https://github.com/pulp-platform/common_cells), [CVFPU](https://github.com/openhwfoundation/cvfpu), [hdl-util HDMI](https://github.com/hdl-util/hdmi), [verilog-ethernet](https://github.com/alexforencich/verilog-ethernet), [verilog-pcie](https://github.com/alexforencich/verilog-pcie), [XS-Verilog-Library](https://github.com/OpenXiangShan/XS-Verilog-Library)
- Accelerators: [NVDLA](https://github.com/nvdla/hw) (NVIDIA's deep-learning accelerator, 914 rows), [Gemmini](https://github.com/ucb-bar/gemmini) (the systolic-array GEMM accelerator as a RoCC on Rocket Chip)
- Conformance: [chipsalliance/sv-tests](https://github.com/chipsalliance/sv-tests), the LRM-chapter corpus — converted into synthesizable device-under-test form under [`test/sv_tests/`](https://github.com/chipsalliance/uhdm2rtlil/tree/main/test/sv_tests)

## Applications

Linter, Simulator, Synthesis tool, Formal tools can use this front-end. They either can be developed as plugins (linked with) or use this front-end as an intermediate step of their compilation flows using the on-disk serialized models (UHDM).

## Presentation
* [WOSET 2020 UHDM (& Surelog) Paper and Presentation](https://woset-workshop.github.io/WOSET2020.html#article-10)

## Contributing to this project

This project is open to contributions from any users! From the commercial vendor to the Verilog enthusiast, all are welcome.
We started maintaining a list of ideas for contribution under [Help Wanted](https://github.com/alainmarcel/Help_Wanted)

## Features

 * The grammars are ANTLR 4 grammars; since version 2.1 they are parsed by recursive-descent parsers generated from them (see [Recursive-descent parsers](#recursive-descent-parsers) below).
 * The preprocessor and the parser ASTs are made persistent on disk using Cap'n'Proto, enabling incremental compilation.
 * The tool is built thread safe and performs multithread parsing.
 * Large files/modules/packages are split for multi-threading compilation.
 * Surelog accepts IEEE Simulator-compliant project specification.
 * Surelog issues Errors/Warning/Info/Notes about language compliance.
 * Surelog allows for pre-compiled packages (UVM, the IEEE VHDL library,...).
 * A comprehensive Python API allows to:
    * listen or visit the Parser grammar and create custom linting rules
    * Visit the design data model and create custom linting rules
    * Customize the message formats
    * Waive messages
 * Surelog creates a [UHDM](https://github.com/chipsalliance/UHDM/) compiled database of the design that can be read by 3rd party tools (Synthesis, Simulator, Linter, Formal...) using the Standard VPI API.

## Recursive-descent parsers

Since version 2.1, Surelog parses with **recursive-descent parsers** generated at build time from its ANTLR grammars ([scripts/generate_rd_parser.py](scripts/generate_rd_parser.py)), instead of ANTLR's own ALL(*) parsers. They build the same parse trees, with the same ANTLR context classes, so every listener and every later stage runs unchanged. Over the full regression (`-rdparser-check`, about 86,000 SystemVerilog and VHDL files and preprocessor inputs), every input that both accept gets an identical tree.

* **2.1:** SystemVerilog and VHDL parsing, the default. On a syntax error the file was handed back to ANTLR, which reported it.
* **2.2:** the parsers report syntax errors themselves, at the token where the parse failed, and recover by dropping the failing statement. The SystemVerilog preprocessor has its own recursive-descent parser too. ANTLR's parsers are no longer called by default.

`-nordparser` parses with ANTLR alone, and `-rdparser-check` runs both parsers and reports the first difference between their trees. Both stay available, and so does the ANTLR runtime.

The parsers are fastest where ANTLR's prediction was slowest: UVM's class-heavy code, and large packages. Measured single-threaded, without a cache (`-nocache -mt 0`), on one run of each regression design. "Parse" is the time Surelog reports for parsing (`-profile`); "total" is the wall-clock time of the whole run, elaboration included.

| design | parse, ANTLR | parse, RD | speedup | total, ANTLR | total, RD | speedup |
|---|---:|---:|---:|---:|---:|---:|
| UVM 1800.2-2020.3.1 package | 31.9 s | 0.68 s | **47x** | 35.5 s | 2.2 s | **16x** |
| Ibex (with its UVM testbench) | 35.5 s | 0.84 s | **42x** | 46.9 s | 9.0 s | **5.2x** |
| SweRV EH1 (with its UVM testbench) | 34.8 s | 1.44 s | **24x** | 46.0 s | 7.5 s | **6.1x** |
| SCR1 | 2.12 s | 0.11 s | **19x** | 2.73 s | 0.50 s | **5.5x** |
| Ariane (CVA6, 2024) | 6.92 s | 0.67 s | **10x** | 9.8 s | 2.6 s | **3.8x** |
| Nyuzi | 2.26 s | 0.25 s | **9x** | 5.9 s | 3.6 s | **1.7x** |
| OpenTitan Earlgrey | 3.19 s | 0.52 s | **6x** | 7.6 s | 3.9 s | **1.9x** |
| SmallBoom (one generated 200k-line file) | 3.47 s | 2.11 s | **1.6x** | 13.0 s | 11.2 s | **1.2x** |
| neorv32 (VHDL) | | | | 1.41 s | 0.61 s | **2.3x** |

## Build instructions and test:

 * Read [`INSTALL`](INSTALL.md) for lightweight checkout (no tests)

```bash
If you had a previous install, remove it first:
  make uninstall  (PREFIX=...)

  make
or
  make debug
or
  make release_no_tcmalloc (For no tcmalloc)
or
  make release_with_python
  
make install (/usr/local/bin and /usr/local/lib by default,
              use PREFIX= for alternative location)
```

For more build/test options and system requirements for building see
[`src/README`](src/README.md) file.

## Use Surelog as an external package with CMake

For your project to use Surelog as an external module, you need to tell CMake where to find Surelog. Note that CMake expects the module directory organized a certain way and Surelog's installation step does that so make sure to run that. You can provide the path to CMake in few different ways -

1. By updating `CMAKE_MODULE_PATH` variable in your project's CMakeLists.txt file by adding the following lines -

```
set(CMAKE_MODULE_PATH ${CMAKE_MODULE_PATH} <absolute or relative path to surelog installation folder>)
find_package(Surelog)
```

2. By providing the location of the surelog installation with the `find_package` command itself, as in the following -
```
find_package(Surelog PATHS <absolute or relative path to surelog installation folder>)
```

3. By providing the location of the surelog installation as a command line parameter when invoking CMake -
```
cmake -DSurelog_DIR=<absolute or relative path to surelog installation folder> -S . -B out
```

For additional help, refer to cmake documentation on external modules.

Once CMake successfully finds Surelog, all you would need is to add the following line after the call to `add_library/add_executable` in your CMakeLists.txt file.
```
target_link_libraries(<your project name> surelog)
```

## Usage

### Surelog commands

 * The executable is located here:
   * build/bin/surelog  (Release build)
   * dbuild/bin/surelog (Debug build)
   * /usr/local/bin/surelog (After install)

 * STANDARD VERILOG COMMAND LINE:
  ```
   -f <file>             Accepts a file containing command line arguments
   -v <file>             Library file
   -sv <file>            Forces this file to be parsed as a SystemVerilog file
   -sverilog             Forces all files to be parsed as SystemVerilog files
   -y <path>             Library directory
   +incdir+<dir>[+<dir>...]  Specifies include paths
   -Idir                 Specifies include paths
   +libext+<extname>+... Specifies the library extensions
   <file>.v              Verilog File
   <file>.sv             SystemVerilog File
   +liborder             Lib Order option (ignored)
   +librescan            Lib Rescan option (ignored)
   +libverbose           Lib Verbose option (ignored)
   +nolibcell            No Lib Cell option (ignored)
   +define+name=value[+name=value...] Defines a macro and optionally its value
   -L <libName>          Defines library compilation order
   -map <mapFile>        Specifies a library mapping file (multiple -map options supported)
   -cfgfile <confiFile>  Specifies a configuration file (multiple -cfgFile options supported)
   -cfg <configName>     Specifies a configuration to use (multiple -cfg options supported)
   -Dvar=value           Same as env var definition for -f files var substitution
   -Pparameter=value     Overrides a toplevel module parameter
```
 * VHDL COMMAND LINE (VHDL-2019, Alpha, see [docs/VHDL.md](docs/VHDL.md)):
```
   <file>.vhd, <file>.vhdl  VHDL source file. The extension alone decides it (any case):
                         every other file is SystemVerilog, and -sv / -sverilog do not change it.
                         VHDL and SystemVerilog files can be mixed on one command line, in any
                         order: design units are found across all files before anything is built.
   -vhdlcond <name>=<value>  Sets a VHDL conditional analysis identifier (LRM 24.2), tested by
                         `if <name> = "<value>" then ... `end. Repeatable; the name is case
                         insensitive and must be a basic identifier (otherwise CM0010, ignored).
                         Overrides the standard identifiers too: VHDL_VERSION ("2019"),
                         TOOL_TYPE ("SYNTHESIS"), TOOL_VENDOR ("chipsalliance"),
                         TOOL_NAME ("Surelog"), TOOL_EDITION (""), TOOL_VERSION (surelog --version).
                         Ex: -vhdlcond TOOL_TYPE=SIMULATION
   -top <entity>         Elaborates this entity as the top (case insensitive) with its last
                         analyzed architecture; -top <lib>@<entity> picks the entity of a library
                         (a bare name prefers work, then the only entity of that name). It names
                         an entity: not a configuration, nor entity(architecture). Without -top,
                         every entity nothing instantiates is a top, except one with a generic
                         that has no default or a port that is unconstrained.
   --work=<lib>, -work <lib>
                         As in GHDL: the VHDL files that follow on the command line are analyzed
                         into library <lib>, up to the next --work (--work=work goes back to work).
                         Ex: surelog -parse -elabuhdm --work=mylib a.vhd b.vhd --work=work top.vhd
                         An entity of library <lib> is the UHDM definition <lib>@<entity>
                         (work@<entity> in work).
   -map <mapFile>        Compiles VHDL files into libraries. A library map file (name it *.map)
                         holds one line per library, paths relative to the map file:
                             library mylib rtl/a.vhd, rtl/pkg/*.vhd;
                             library other other/*.vhd;
                         Repeatable. The files a map names need not be on the command line.
                         Without -map, the *.map files of the source directories are read.
                         Every other file is analyzed into work. `library mylib; use mylib.p.all;`
                         and `entity mylib.e` then designate the units of mylib, and
                         `use mylib.p` and `use work.p` name different packages.
   -v <file>.vhd         VHDL library cell file: its entities are bound where instantiated and
                         are never implicit tops.
   -y <dir> +libext+.vhd VHDL library directory: <dir>/<name>.vhd is read when it declares entity
                         <name>, as a library cell (see -v). The default +libext is .v+.sv only.
   -sepcomp, -link       Separate compilation (see SEPARATE COMPILATION FLOW OPTIONS below) carries
                         VHDL: each -sepcomp step analyzes its VHDL files (syntax errors are
                         reported then) and records each with its library (--work or -map) and
                         the -vhdlcond identifiers of the step; -link analyzes them again into
                         the same libraries, under the same conditions, and elaborates the
                         whole design, SystemVerilog and VHDL together.
                         Ex: surelog -init
                             surelog -sepcomp --work=mylib rtl/mylib/*.vhd
                             surelog -sepcomp -vhdlcond TOOL_TYPE=SIMULATION tb_pkg.vhd
                             surelog -sepcomp top.vhd top_wrapper.sv
                             surelog -link -elabuhdm
   -noprecompiledcache   Does not read the precompiled IEEE library (<bin>/pkg/ieee/ieee.uhdm):
                         calls to std_logic_1164, numeric_std, ... subprograms are then left
                         unbound unless the package sources are given. Sources given on the
                         command line always win over a precompiled package of the same name.
   Not applying to VHDL:
     -Pname=value        does not override a VHDL top's generic (EL0541, unknown parameter)
     -cfg <configName>   selects SystemVerilog configurations only; a VHDL configuration
                         declaration in the sources is honored where it binds an instance
     +define+, +incdir+  VHDL has no preprocessor (use -vhdlcond)
     -fileunit           VHDL files are always analyzed together, as one set
   Ex:
     surelog -parse -elabuhdm pkg.vhd counter.vhd top.vhd           # VHDL only
     surelog -parse -elabuhdm pkg.vhd vreg.vhd top.sv               # SV instantiates VHDL
     surelog -parse -elabuhdm sv_lib.sv vtop.vhd                    # VHDL instantiates SV
     surelog -parse -elabuhdm -top neorv32_top rtl/core/*.vhd       # choose the top
     surelog -parse -elabuhdm -map lib.map -y cells +libext+.vhd top.vhd
     surelog -parse -elabuhdm --work=mylib lib/*.vhd --work=work top.vhd
```
 * EDA TOOLS COMPATIBILITY OPTIONS:
 ```
  -cmd_ign <cmd> <argc> Ignore <cmd> when encountered and drop <argc> arguments
  -cmd_ren <flag1> <flag2> rename <flag1> into <flag2> when encountered 
  -cmd_mrg <flag1> <flag2> merge <flag1> argument into a unified <flag2> '+' argument when encountered 
```
 * FLOWS OPTIONS:
 ```
   -fileunit             Compiles each Verilog file as an independent compilation unit (under slpp_unit/ if -writepp used)
   -diffcompunit         Compiles both all files as a whole unit and separate compilation units to perform diffs
   -parse                Parse/Compile/Elaborate/Produces UHDM.
   -top/--top-module <module> Top level module for elaboration (multiple cmds ok)
   -bb_mod <module>      Blackbox module (multiple cmds ok, ex: -bb_mod work@top)
   -bb_inst <instance>   Blackbox instance (multiple cmds ok, ex: -bb_inst work@top.u1)
   -noparse              Turns off Parsing & Compilation & Elaboration
   -nocomp               Turns off Compilation & Elaboration
   -noelab               Turns off Elaboration
   -parseonly            Only Parses, reloads Preprocessor saved db
   -elabuhdm             Forces UHDM/VPI Full Elaboration/Uniquification, default is the Folded Model.
                         A client application can elect to perform the full elaboration after reading back the UHDM db by invoking the Elaborator listener.
   -batch <batch.txt>    Runs all the tests specified in the file in batch mode. Tests are expressed as one full command line per line.
   -pythonlistener       Enables the Parser Python Listener
   -pythonlistenerfile <script.py> Specifies the AST python listener file
   -pythonevalscriptperfile <script.py>  Eval the Python script on each source file (Multithreaded)
   -pythonevalscript <script.py> Eval the Python script at the design level
   -nopython             Turns off all Python features, including waivers
   -withpython           Turns on all Python features, including waivers (Requires to build with python (SURELOG_WITH_PYTHON=1)
   -strictpythoncheck    Turns on strict Python checks
   -mt/--threads <nb_max_treads>   0 up to 512 max threads, 0 or 1 being single threaded, if "max" is given, the program will use one thread per core on the host
   -mp <nb_max_processes> 0 up to 512 max processes, 0 or 1 being single process
   -lowmem               Minimizes memory high water mark (uses multiple staggered processes for preproc, parsing and elaboration)
   -split <line number>  Split files or modules larger than specified line number for multi thread compilation
   -timescale=<timescale> Specifies the overall timescale
   -nobuiltin            Do not parse SV builtin classes (array...)

 Example:
  surelog top.sv -parse -d uhdm

```
 * SEPARATE COMPILATION FLOW OPTIONS:
 ```
  -init                  Initializes cache for separate compile flow
  -sepcomp               Separate compilation, each invocation of surelog creates a compilation unit (Optional -nohash)
                         Each -sepcomp step can run in parallel
  -link                  Links and elaborates the separately compiled files (Optional -nohash and -elabuhdm)
                         The steps are linked in the order they were first compiled (a step compiled
                         again keeps its place), and packages are compiled after the packages they
                         import or name (p::x), whatever the order of their files or steps.
                         VHDL files are carried too, with their library and -vhdlcond identifiers.

  Example:
    surelog -init
    surelog pkg1.sv pkg2.sv -sepcomp
    surelog top.sv -sepcomp 
    surelog -link 

``` 

 * YOSYS AND VERILATOR FEATURES:
   To enable feature:
   ```
   --enable-feature=<feature1>,<feature2>

   ```
   To disable feature:
   ```
   --disable-feature=<feature1>,<feature2>
   ```
   Possible features:
   ```
   parametersubstitution	Enables/Disables substitution of assignment patterns in parameters
   letexprsubstitution          Enables/Disables Let expr substitution
   ```
 * TRACES OPTIONS:
```
   -d <int>              Debug <level> 1-4, lib, ast, inst, incl, uhdm, coveruhdm, cache
   -nostdout             Mutes Standard output
   -verbose              Gives verbose processing information
   -profile              Gives Profiling information
```
 * OUTPUT OPTIONS:
``` 
   -l <file>             Specifies log file, default is surelog.log under output dir
   -odir/--Mdir <dir>    Specifies the output directory, default is ./
   -writeppfile <file>   Writes out Preprocessor output in file (all compilation units will override this file)
   -writepp              Writes out Preprocessor output (all compilation units will generate files under slpp_all/ or slpp_unit/)
   -lineoffsetascomments Writes the preprocessor line offsets as comments as opposed as parser directives
   -nocache              Default allows to create a cache for include files, this option prevents it
   -cache <dir>          Specifies the cache directory, default is slpp_all/cache or slpp_unit/cache
   -nohash               Don't use hash mechanism for cache file path, always treat cache as valid (no timestamp/dependency check)
   -createcache          Create cache for precompiled packages
   -filterdirectives     Filters out simple directives like default_nettype in pre-processor's output
   -filterprotected      Filters out protected regions in pre-processor's output
   -filtercomments       Filters out comments in pre-processor's output
   -rdparser             Preprocesses and parses SystemVerilog, and parses VHDL, with the recursive-descent parsers generated
                         from the ANTLR grammars (the default); they report syntax errors at the token
                         where the parse failed and recover by dropping the failing statement
   -nordparser           Parses with the ANTLR parsers only
   -rdparser-check       Parses with both and reports the first difference between their parse trees
                         Without any of the three, SURELOG_RDPARSER=off|on|check selects the parser
   -outputlineinfo       Outputs SLline directives in pre-processor's output
   -pploc                Output message location in terms of post preprocessor location
   -noinfo               Filters out INFO messages
   -nonote               Filters out NOTE messages
   -nowarning            Filters out WARNING messages
   -synth                Reports and removes the non-synthesizable constructs, for a synthesis
                         front end reading the UHDM model.
                         Honors //pragma translate_off  ,  //pragma translate_on
                         Kept: assertions (immediate and concurrent assert, assume, cover,
                         restrict, properties, sequences, $past, $rose, $fell, $stable, ...)
                         and the display and severity tasks ($display, $write, $info,
                         $warning, $error, $fatal, $finish), in initial blocks too.
                         VHDL: drops (with a warning naming it)
                           - a process with a `wait for` or a bare `wait;`,
                           - file and access (TEXTIO `line`) objects, real and time signals
                             and variables, shared variables,
                           - every statement or concurrent assignment that uses one of them,
                             `now` or a non-synthesizable system call.
                         `after` delays are ignored with or without -synth. A VHDL `report`
                         is $display (severity note), $warning, $error or $fatal, and an
                         assertion's report its else action, with or without -synth.
   -formal               Same as -synth
   -o <path>             Turns on all compilation stages, produces all outputs under that path
   -cd <dir>             Internally change directory to <dir>
   -exe <command>        Post execute a system call <command>, passes it the preprocessor file list.
   --help                This help
   --version             Surelog version and build date
```   
 * RETURN CODE
``` 
   Bit mask the return code, more than 1 bit can be on.
     0   - No issues
     0x1 - Fatal error(s)
     0x2 - Syntax error(s)
     0x4 - Error(s)
```
### C++ API

 * Surelog comes in the form of a library libsurelog.a and can be linked to an executable.
 * Extensive API is provided to browse:
   * the preprocessor file contents in AST form,
   * the post-parsing file contents in AST form,
   * the non-elaborated and elaborated design/testbench data model.
   * the UHDM or IEEE VPI Object Model.
 * Creating your own executable using libsurelog.a is discussed in [`src/README`](src/README.md) file.
 * Three examples executable source file [`src/hellosureworld.cpp`](src/hellosureworld.cpp), [`src/hellouhdm.cpp`](src/hellouhdm.cpp),  [`src/hellodesign.cpp`](src/hellodesign.cpp) illustrate how to navigate the Surelog internal data structure or the UHDM "VPI Standard Object Model" of the design using the libsurelog.a library.

### Python API
 
 * The most powerful Python API is the UHDM Python wrapper. It can be used independently of Surelog python's API and build options. See [UHDM Python API](https://github.com/chipsalliance/UHDM#python-api)   
 * By default Surelog does not build the Python API, See  [`src/README`](src/README.md)
 * The Python API is operating on the Preprocessor and Parser ASTs. It is not supporting elaboration. Post-elaborated API seekers need to the use UHDM C/C++ API.
 * The file [`slformatmsg.py`](src/API/slformatmsg.py) illustrates how messages can be reformated.
   * Place a modified version of this file either in the execution directory, or install directory /usr/local/lib/surelog-python

 * A simple example of creating a new error message and generating errors can be found here: [`python_listener.py`](src/API/python_listener.py)

 * A simple example for design-level data model exploration can be found here: [`myscriptPerDesign.py`](tests/UnitPython/myscriptPerDesign.py)

 * The complete Python API is described in the following files: [`SLAPI.h`](src/API/SLAPI.h) [`vobjecttypes`](src/API/vobjecttypes.py)

 * Waivers can be installed in slwaivers.py files in the execution directory or install directory /usr/local/lib/surelog-python

### Large design compilation on Linux
 * It is recommended to use the -lowmem -mp <nb processor> options in conjunction for large designs.
 * The preprocessing will occur using one process, but the parsing will occur using multiple processes.
 * The elaboration and UHDM creation will use a single process.
 * Surelog spawns sub-Surelog processes to achieve the overall compilation.
 * Or course don't use the -nocache option to benefit from incremental compilation and reuse cached parsed files 

### Batch mode operations

  * A utility script [`tests/create_batch_script.tcl`](tests/create_batch_script.tcl) generates batch command files for large unit test regressions. See the script's internal help.

## Projects using Surelog:
* [Yosys SystemVerilog plugin](https://github.com/antmicro/yosys-systemverilog) Yosys plugin using Surelog/UHDM to add read_systemverilog command to Yosys
* [Surelog/UHDM/Yosys/Verilator](https://github.com/chipsalliance/UHDM-integration-tests) Full SystemVerilog Synthesis / Simulation flow
* [https://github.com/siliconcompiler/siliconcompiler](https://github.com/siliconcompiler/siliconcompiler) A modular build system for hardware

## Sister project:
* [UHDM](https://github.com/chipsalliance/UHDM/) - Mixed HDL SystemVerilog/VHDL VPI API for interfacing with 3rd party tools
* [uhdm2rtlil](https://github.com/chipsalliance/uhdm2rtlil) - Mixed HDL SystemVerilog/VHDL frontend for Yosys by the way of Surelog/UHDM/RTLIL
* [synlig](https://github.com/chipsalliance/synlig) - SystemVerilog frontend for Yosys by the way the Yosys AST 

## Similar projects:
* [hdlConvertor](https://github.com/Nic30/hdlConvertor/) - SystemVerilog and VHDL parser, preprocessor and code generator for Python/C++ written in C++
* [cl-vhdl](https://github.com/mabragor/cl-vhdl) - lisp, Parser of VHDL into lisp-expressions
* [HDL_ANTLR4](https://github.com/denisgav/HDL_ANTLR4) - C# projects that use ANTLR4 library to analyse VHDL and Verilog code
* [hdlparse](https://github.com/kevinpt/hdlparse/) - vhdl/verilog parser in python
* [ieee1800_2017](https://github.com/veriktig/ieee1800_2017) - Java, SystemVerilog preprocessor
* [Pyverilog](https://github.com/PyHDI/Pyverilog) - python verilog toolkit
* [pyVHDLParser](https://github.com/Paebbels/pyVHDLParser) - python vhdl parser with 2008 support
* [rust_hdl](https://github.com/kraigher/rust_hdl) - rust vhdl 2008 parser
* [slang](https://github.com/MikePopoloski/slang) - Parser and compiler library for SystemVerilog.
* [yosys-slang](https://github.com/povik/yosys-slang) - SystemVerilog frontend for Yosys
* [sv-parser](https://github.com/dalance/sv-parser) - Rust, SystemVerilog parser library fully compliant with IEEE 1800-2017
* [systemc-clang](https://github.com/anikau31/systemc-clang) - SystemC Parser using the Clang Front-end
* [v2sc](https://github.com/denisgav/v2sc) - vhdl to systemc
* [veelox](https://github.com/martinda/veelox) - Java+ANTLR,  An experiment in SystemVerilog Preprocessing
* [verilog-parser](https://github.com/ben-marshall/verilog-parser) - A Flex/Bison Parser for the IEEE 1364-2001 Verilog Standard.
* [vbpp](https://github.com/balanx/vbpp) - C, Verilog PreProcessor
* [tree-sitter-verilog](https://github.com/tree-sitter/tree-sitter-verilog) - JS, Verilog grammar for tree-sitter
* [Verilog-Perl](https://metacpan.org/pod/Verilog-Perl)
* [vpp.pl](https://www.beyond-circuits.com/wordpress/vpp-pl-man-page/) - verilog preprocessor with integrated Perl
* [sv2v](https://github.com/zachjs/sv2v)- Haskell, SystemVerilog to Verilog
