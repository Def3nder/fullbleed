// Read a running FullBleed the way a screen reader does. Input goes to its
// window as messages, and nothing here depends on who owns the foreground.
using System;
using System.Diagnostics;
using System.Runtime.InteropServices;
using System.Threading;
using System.Windows.Automation;
using System.Windows.Automation.Text;

static class AccessTest {
    [DllImport("user32")] static extern bool PostMessage(IntPtr window, uint message, IntPtr w, IntPtr l);
    static int selections, edits, failures;

    static void Check(bool ok, string what) {
        Console.WriteLine((ok ? "ok    " : "FAIL  ") + what);
        if (!ok) failures++;
    }
    static bool Until(Func<bool> done) {
        for (int i = 0; i < 100; i++) {
            try { if (done()) return true; } catch (ElementNotAvailableException) { }
            Thread.Sleep(50);
        }
        return false;
    }
    static AutomationElement Child(AutomationElement parent, AutomationProperty property, object value, TreeScope scope) {
        return parent.FindFirst(scope, new PropertyCondition(property, value));
    }
    static TextPatternRange Start(TextPattern text, TextUnit unit) {
        var range = text.DocumentRange.Clone();
        range.MoveEndpointByRange(TextPatternRangeEndpoint.End, range, TextPatternRangeEndpoint.Start);
        range.ExpandToEnclosingUnit(unit);
        return range;
    }
    static string Here(TextPattern text, TextUnit unit) {
        var range = text.GetSelection()[0].Clone();
        range.ExpandToEnclosingUnit(unit);
        return range.GetText(-1);
    }

    [MTAThread]
    static int Main(string[] args) {
        var process = Process.GetProcessById(int.Parse(args[0]));
        if (!Until(() => { process.Refresh(); return process.MainWindowHandle != IntPtr.Zero; })) { Console.WriteLine("No window"); return 2; }
        var handle = process.MainWindowHandle;
        // A focus handler is what tells Windows that a client is listening.
        Automation.AddAutomationFocusChangedEventHandler((s, e) => { });
        AutomationElement editor = null;
        Until(() => (editor = Child(AutomationElement.FromHandle(handle), AutomationElement.AutomationIdProperty, "document", TreeScope.Children)) != null);
        if (editor == null) { Console.WriteLine("FAIL  the document is missing"); return 1; }
        var window = AutomationElement.FromHandle(handle);
        var text = (TextPattern)editor.GetCurrentPattern(TextPattern.Pattern);
        string all = text.DocumentRange.GetText(-1);
        Check(editor.Current.Name.StartsWith("note.md") && editor.Current.ControlType == ControlType.Edit, "the editor has a name and a type");
        Check(all.StartsWith("# Überschrift 🩸 eins\n\nEin Satz"), "the text is complete");

        foreach (var unit in new[] { TextUnit.Character, TextUnit.Word, TextUnit.Line, TextUnit.Paragraph }) {
            var range = Start(text, unit);
            string joined = range.GetText(-1);
            int count = 1, back = 0;
            while (range.Move(unit, 1) == 1 && count < 5000) { joined += range.GetText(-1); count++; }
            while (range.Move(unit, -1) == -1 && back < 5000) back++;
            Check(joined == all && back == count - 1, unit + ": " + count + " units cover the document in both directions");
        }
        var word = Start(text, TextUnit.Word);
        word.Move(TextUnit.Word, 1);
        Check(word.GetText(-1) == "Überschrift ", "words include their trailing space");
        var part = text.DocumentRange.FindText("e\u0301", false, false);
        part.MoveEndpointByRange(TextPatternRangeEndpoint.End, part, TextPatternRangeEndpoint.Start);
        part.ExpandToEnclosingUnit(TextUnit.Character);
        Check(part.GetText(-1) == "e\u0301", "a combined accent is one character");

        TextPatternRange found = null;
        Check(Until(() => (found = text.DocumentRange.FindText("ORDNER", false, true)).GetBoundingRectangles().Length == 1), "visible text has a position");
        var box = found.GetBoundingRectangles()[0];
        var near = text.RangeFromPoint(new System.Windows.Point(box.X + 2, box.Y + box.Height / 2));
        near.ExpandToEnclosingUnit(TextUnit.Word);
        Check(near.GetText(-1) == "ordner_name" && editor.Current.BoundingRectangle.Contains(box), "a point leads back to its word");
        found.Select();
        Check(Until(() => text.GetSelection()[0].GetText(-1) == "ordner"), "a client can select text");

        Automation.AddAutomationEventHandler(TextPattern.TextSelectionChangedEvent, editor, TreeScope.Element, (s, e) => Interlocked.Increment(ref selections));
        Automation.AddAutomationEventHandler(TextPattern.TextChangedEvent, editor, TreeScope.Element, (s, e) => Interlocked.Increment(ref edits));
        Thread.Sleep(300);
        string line = Here(text, TextUnit.Line);
        PostMessage(handle, 0x100, (IntPtr)0x28, (IntPtr)1);
        PostMessage(handle, 0x101, (IntPtr)0x28, unchecked((IntPtr)(long)0xC0000001));
        Check(Until(() => selections > 0 && Here(text, TextUnit.Line) != line), "moving down announces another line of the wrapped paragraph");
        PostMessage(handle, 0x102, (IntPtr)'ß', (IntPtr)1);
        Check(Until(() => edits > 0 && text.DocumentRange.GetText(-1).Length == all.Length + 1), "typing announces the change");

        int unnamed = 0;
        foreach (AutomationElement button in window.FindAll(TreeScope.Descendants, new PropertyCondition(AutomationElement.ControlTypeProperty, ControlType.Button)))
            if (button.Current.Name.Length == 0) { unnamed++; Console.WriteLine("      unnamed " + button.Current.ClassName + " at " + button.Current.BoundingRectangle); }
        Check(unnamed == 0, "every button has a name");
        Automation.RemoveAllEventHandlers();
        return failures == 0 ? 0 : 1;
    }
}
