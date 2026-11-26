// Pre-script for the full auto-analysis run: keeps the slow/noisy analyzers off so analysis stays in the
// real code (started from the .pdata function entries) instead of spraying into the protector blob.
// @category Breakpoint
import ghidra.app.script.GhidraScript;
import java.util.Map;

public class SetAnalysisOptions extends GhidraScript {
    @Override
    public void run() throws Exception {
        String[][] opts = {
            {"Aggressive Instruction Finder", "false"},
            {"Decompiler Parameter ID", "false"},
            {"Non-Returning Functions - Discovered", "true"},
        };
        Map<String, String> cur = getCurrentAnalysisOptionsAndValues(currentProgram);
        for (String[] o : opts) {
            if (cur.containsKey(o[0])) { setAnalysisOption(currentProgram, o[0], o[1]); println("set " + o[0] + " = " + o[1]); }
            else println("option not found: " + o[0]);
        }
        for (Map.Entry<String, String> e : getCurrentAnalysisOptionsAndValues(currentProgram).entrySet())
            if (!e.getKey().contains(".")) println("opt " + e.getKey() + " = " + e.getValue());
    }
}
