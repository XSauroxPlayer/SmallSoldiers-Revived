// Exports every function's decompiled C, plus a function index and a string xref index.
// Usage (headless postScript): -postScript ExportDecomp.java <outdir>
// @category CrazyDrake
import ghidra.app.decompiler.DecompInterface;
import ghidra.app.decompiler.DecompileOptions;
import ghidra.app.decompiler.DecompileResults;
import ghidra.app.script.GhidraScript;
import ghidra.program.model.data.StringDataInstance;
import ghidra.program.model.listing.Data;
import ghidra.program.model.listing.DataIterator;
import ghidra.program.model.listing.Function;
import ghidra.program.model.symbol.Reference;

import java.io.File;
import java.io.PrintWriter;

public class ExportDecomp extends GhidraScript {
    @Override
    protected void run() throws Exception {
        String[] args = getScriptArgs();
        File out = new File(args.length > 0 ? args[0] : "decomp");
        out.mkdirs();

        DecompInterface ifc = new DecompInterface();
        ifc.setOptions(new DecompileOptions());
        ifc.openProgram(currentProgram);

        try (PrintWriter all = new PrintWriter(new File(out, "all.c"), "UTF-8");
             PrintWriter idx = new PrintWriter(new File(out, "functions.tsv"), "UTF-8")) {
            idx.println("address\tname\tsize\tcallers");
            for (Function f : currentProgram.getFunctionManager().getFunctions(true)) {
                if (monitor.isCancelled()) break;
                idx.printf("%s\t%s\t%d\t%d%n", f.getEntryPoint(), f.getName(),
                        f.getBody().getNumAddresses(), f.getCallingFunctions(monitor).size());
                if (f.isThunk() || f.isExternal()) continue;
                DecompileResults r = ifc.decompileFunction(f, 120, monitor);
                all.printf("%n// ===== %s @ %s =====%n", f.getName(), f.getEntryPoint());
                if (r != null && r.decompileCompleted()) {
                    all.print(r.getDecompiledFunction().getC());
                } else {
                    all.printf("// decompilation failed: %s%n", r == null ? "null" : r.getErrorMessage());
                }
            }
        }

        try (PrintWriter s = new PrintWriter(new File(out, "strings.tsv"), "UTF-8")) {
            s.println("address\tstring\treferenced_from");
            DataIterator it = currentProgram.getListing().getDefinedData(true);
            while (it.hasNext()) {
                Data d = it.next();
                if (!d.hasStringValue()) continue;
                String v = StringDataInstance.getStringDataInstance(d).getStringValue();
                if (v == null) continue;
                StringBuilder refs = new StringBuilder();
                for (Reference ref : getReferencesTo(d.getAddress())) {
                    Function f = getFunctionContaining(ref.getFromAddress());
                    if (refs.length() > 0) refs.append(',');
                    refs.append(f != null ? f.getName() : ref.getFromAddress().toString());
                }
                s.printf("%s\t%s\t%s%n", d.getAddress(), v.replace("\t", "\\t").replace("\n", "\\n").replace("\r", "\\r"), refs);
            }
        }
        ifc.dispose();
    }
}
