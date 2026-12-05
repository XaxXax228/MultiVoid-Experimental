#if WINDOWS
namespace MultiVoidSetup;

internal sealed class SetupForm : Form
{
    private readonly TextBox gameFolder = new() { Dock = DockStyle.Fill };
    private readonly Button browse = new() { Text = "Browse…", AutoSize = true };
    private readonly Button install = new() { Text = "Install / repair", AutoSize = true };
    private readonly Button remove = new() { Text = "Uninstall", AutoSize = true };
    private readonly Label status = new() { Dock = DockStyle.Fill, AutoEllipsis = true, Text = "Select the game folder to continue." };
    private bool busy;

    internal SetupForm()
    {
        Text = $"MultiVoid Experimental Sync {ReleaseInfo.Build} Setup";
        ClientSize = new Size(595, 206);
        FormBorderStyle = FormBorderStyle.FixedDialog;
        MaximizeBox = false;
        StartPosition = FormStartPosition.CenterScreen;
        var layout = new TableLayoutPanel { Dock = DockStyle.Fill, ColumnCount = 2, Padding = new Padding(16) };
        layout.ColumnStyles.Add(new ColumnStyle(SizeType.Percent, 100));
        layout.ColumnStyles.Add(new ColumnStyle(SizeType.AutoSize));
        AddWide(new Label { Text = "Voices of the Void 0.9.0n game folder", AutoSize = true, Margin = new Padding(3, 5, 3, 5) });
        layout.Controls.Add(gameFolder);
        layout.Controls.Add(browse);
        AddWide(new Label { Text = "Setup creates a private game copy and save directory. Allow about 8 GiB.", AutoSize = true,
            Margin = new Padding(3, 10, 3, 8) });
        AddWide(status);
        var actions = new FlowLayoutPanel { Dock = DockStyle.Fill, AutoSize = true, FlowDirection = FlowDirection.RightToLeft };
        actions.Controls.Add(install);
        actions.Controls.Add(remove);
        AddWide(actions);
        Controls.Add(layout);

        Shown += async (_, _) =>
        {
            try
            {
                var candidates = await Task.Run(() => Paths.FindGames().ToArray());
                if (candidates.Length == 1 && string.IsNullOrWhiteSpace(gameFolder.Text)) gameFolder.Text = candidates[0];
            }
            catch (IOException) { status.Text = "Choose the game folder using Browse."; }
            catch (UnauthorizedAccessException) { status.Text = "Choose the game folder using Browse."; }
        };
        browse.Click += (_, _) =>
        {
            using var dialog = new FolderBrowserDialog { Description = "Select the folder containing VotV.exe", ShowNewFolderButton = false };
            if (Directory.Exists(gameFolder.Text)) dialog.SelectedPath = gameFolder.Text;
            if (dialog.ShowDialog(this) == DialogResult.OK) gameFolder.Text = dialog.SelectedPath;
        };
        install.Click += async (_, _) => await ChangeInstallation(false);
        remove.Click += async (_, _) =>
        {
            if (MessageBox.Show(this, "Uninstall the private game copy and keep saved data?", Text,
                MessageBoxButtons.YesNo, MessageBoxIcon.Question) == DialogResult.Yes)
                await ChangeInstallation(true);
        };
        FormClosing += (_, e) => { if (busy) e.Cancel = true; };
        AcceptButton = install;

        void AddWide(Control control)
        {
            layout.Controls.Add(control);
            layout.SetColumnSpan(control, 2);
        }
    }

    private async Task ChangeInstallation(bool uninstall)
    {
        busy = true;
        browse.Enabled = install.Enabled = remove.Enabled = false;
        var selectedGame = gameFolder.Text.Trim();
        var updates = new Progress<string>(message => status.Text = message);
        try
        {
            await Task.Run(() =>
            {
                using var installation = new Installation(Paths.DefaultProfile, ((IProgress<string>)updates).Report);
                if (uninstall) installation.Uninstall();
                else installation.Install(string.IsNullOrEmpty(selectedGame)
                    ? installation.Current?.Source ?? throw new IOException("Choose the Voices of the Void game folder.")
                    : selectedGame, null, null);
            });
        }
        catch (Exception error)
        {
            status.Text = "Setup could not complete.";
            MessageBox.Show(this, error.Message, Text, MessageBoxButtons.OK, MessageBoxIcon.Error);
        }
        finally
        {
            busy = false;
            browse.Enabled = install.Enabled = remove.Enabled = true;
        }
    }
}
#endif
