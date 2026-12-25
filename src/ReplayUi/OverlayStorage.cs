using System.ComponentModel;
using System.IO;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Media;
using System.Windows.Media.Imaging;

namespace Rewind.Preview;
public partial class OverlayWindow
{
    private sealed record UsageNode(string Name, string? Path, long Bytes, long Files, UsageNode[] Children, DateTime Date = default, string Game = "");
    private sealed record UsageBucket(string Name, UsageNode Node, Color Color);
    private sealed record UsageSnapshot(long Total, int Events, UsageBucket[] Buckets, Dictionary<string, Color> Colors);
    private sealed class StorageBucketItem(UsageBucket bucket, string sizeText, BitmapSource? brandIcon, SolidColorBrush iconBackground,
        SolidColorBrush iconForeground, string iconAutomationName, bool isSelected) : INotifyPropertyChanged
    {
        private static readonly PropertyChangedEventArgs IsSelectedChangedArgs = new(nameof(IsSelected));
        private bool _isSelected = isSelected;
        public UsageBucket Bucket { get; } = bucket;
        public string Name => Bucket.Name;
        public string SizeText { get; } = sizeText;
        public BitmapSource? BrandIcon { get; } = brandIcon;
        public SolidColorBrush IconBackground { get; } = iconBackground;
        public SolidColorBrush IconForeground { get; } = iconForeground;
        public string IconAutomationName { get; } = iconAutomationName;
        public Visibility BrandVisibility => BrandIcon is not null ? Visibility.Visible : Visibility.Collapsed;
        public Visibility FallbackIconVisibility => BrandIcon is null ? Visibility.Visible : Visibility.Collapsed;
        public bool IsSelected
        {
            get => _isSelected;
            set
            {
                if (_isSelected == value) return;
                _isSelected = value;
                PropertyChanged?.Invoke(this, IsSelectedChangedArgs);
            }
        }
        public event PropertyChangedEventHandler? PropertyChanged;
    }
    private sealed record StorageDetailItem(string? FilePath, string Title, string Subtitle, BitmapSource? BrandIcon,
        SolidColorBrush IconBackground, SolidColorBrush IconForeground, string IconAutomationName)
    {
        public Visibility BrandVisibility => BrandIcon is not null ? Visibility.Visible : Visibility.Collapsed;
        public Visibility FallbackIconVisibility => BrandIcon is null ? Visibility.Visible : Visibility.Collapsed;
    }
    private UsageSnapshot? _usageSnapshot;
    private sealed record UsageEntryKey(string File, string Game, long Bytes, DateTime Date);
    private UsageEntryKey[]? _usageEntries;
    private string? _usageLanguage;
    private CancellationTokenSource? _usageCancellation;
    private string? _usageGame;
    private string _usageSort = "size";
    private bool _usageAscending;
    private StorageBucketItem[] _usageBucketItems = [];
    private readonly Dictionary<string, (BitmapSource Icon, Color Color)> _storageBranding = new(StringComparer.OrdinalIgnoreCase);
    private readonly HashSet<string> _storageBrandingRequested = new(StringComparer.OrdinalIgnoreCase);
    private static readonly Color DefaultStorageColor = Color.FromRgb(139, 165, 181);
    private static readonly Color[] StoragePalette =
    [
        Color.FromRgb(177, 193, 166), Color.FromRgb(139, 165, 181), Color.FromRgb(188, 169, 128),
        Color.FromRgb(164, 148, 173), Color.FromRgb(166, 140, 131), Color.FromRgb(141, 177, 171)
    ];

    private async void OnRefreshStorageUsage(object sender, RoutedEventArgs args)
    {
        try { await RefreshStorageUsageAsync(true); }
        catch (Exception error)
        {
            StorageUsageMessage.Text = Localization.Text("Message.CouldNotRefreshTheLibrary");
            _telemetry.Event("storage-usage-error", new { error.Message });
        }
    }

    public async Task RefreshStorageUsageAsync(bool force = false)
    {
        _usageCancellation?.Cancel(); using var cancellation = new CancellationTokenSource(); _usageCancellation = cancellation;
        ApplyStorageSnapshot();
        StorageUsageMessage.Text = Localization.Text("Message.Refreshing"); StorageCatalogProgress.Visibility = Visibility.Visible;
        try
        {
            await _libraryIndex.ScanAsync(CatalogRoots(), _clips.ToArray(), cancellation.Token, force);
            if (_closing || cancellation.IsCancellationRequested) return;
            ApplyStorageSnapshot(); StorageUsageMessage.Text = _libraryIndex.Warning ?? (_usageSnapshot?.Events == 0 ? Localization.Text("Message.NoClipsFound") : "");
        }
        catch (OperationCanceledException) when (cancellation.IsCancellationRequested) { }
        catch (Exception error) when (error is IOException or UnauthorizedAccessException or ArgumentException)
        { StorageUsageMessage.Text = Localization.Text("Message.CouldNotRefreshTheLibrary"); _telemetry.Event("storage-usage-error", new { error.Message }); }
        finally { if (ReferenceEquals(_usageCancellation, cancellation)) { _usageCancellation = null; StorageCatalogProgress.Visibility = Visibility.Collapsed; } }
    }

    private void ApplyStorageSnapshot()
    {
        LibraryEntry[] entries = _libraryIndex.ReadSnapshot(CatalogRoots(), [], false);
        // Предпросмотр и повторная сверка каталога не меняют состав таблицы хранения.
        UsageEntryKey[] keys = entries.OrderBy(entry => entry.Clip.Video, StringComparer.OrdinalIgnoreCase)
            .Select(entry => new UsageEntryKey(entry.Clip.Video, entry.Game, entry.Bytes, entry.CreatedUtc)).ToArray();
        if (_usageEntries is not null && _usageLanguage == Localization.Language && _usageEntries.SequenceEqual(keys)) return;
        _usageEntries = keys;
        _usageLanguage = Localization.Language;
        UsageBucket[] buckets = entries.GroupBy(entry => entry.Game, StringComparer.OrdinalIgnoreCase).OrderByDescending(group => group.Sum(entry => entry.Bytes)).Select((group, index) =>
        {
            UsageNode[] files = group.Select(entry => new UsageNode(Path.GetFileName(entry.Clip.Video), entry.Clip.Video, entry.Bytes, 1, [], entry.CreatedUtc, group.Key)).ToArray();
            return new UsageBucket(group.Key, new(group.Key, null, files.Sum(file => file.Bytes), files.Length, files), _storageBranding.TryGetValue(group.Key, out var brand) ? brand.Color : StoragePalette[index % StoragePalette.Length]);
        }).ToArray();
        var bucketColors = new Dictionary<string, Color>(buckets.Length, StringComparer.OrdinalIgnoreCase);
        foreach (UsageBucket bucket in buckets) bucketColors[bucket.Name] = bucket.Color;
        _usageSnapshot = new(entries.Sum(entry => entry.Bytes), entries.Length, buckets, bucketColors);
        StorageVolumeText.Text = "";
        StorageUsageTotal.Text = entries.Length == 0 ? "—" : FormatBytes(_usageSnapshot.Total);
        StorageUsageTotal.ToolTip = Localization.Format("Format.FileCount", entries.Length);
        StorageChart.Visibility = entries.Length == 0 ? Visibility.Hidden : Visibility.Visible;
        StorageChart.SetSlices(buckets.Select(bucket => new StorageSlice(bucket.Name, bucket.Node.Bytes, bucket.Color)).ToArray(), _usageSnapshot.Total, entries.Length);
        if (_usageGame is not null && !buckets.Any(bucket => string.Equals(bucket.Name, _usageGame, StringComparison.OrdinalIgnoreCase))) _usageGame = null;
        string iconPrefix = Localization.Text("Message.IconFor");
        _usageBucketItems = buckets.Select(bucket =>
        {
            BitmapSource? brandIcon = _storageBranding.TryGetValue(bucket.Name, out var brand) ? brand.Icon : null;
            return new StorageBucketItem(
                bucket,
                FormatBytes(bucket.Node.Bytes),
                brandIcon,
                StorageIconBackground(bucket.Color),
                FrozenBrush(bucket.Color),
                iconPrefix + bucket.Name,
                string.Equals(bucket.Name, _usageGame, StringComparison.OrdinalIgnoreCase));
        }).ToArray();
        StorageBuckets.ItemsSource = _usageBucketItems;
        ShowStorageFiles();
        LoadStorageBranding(buckets.Select(bucket => bucket.Name));
    }

    private static SolidColorBrush StorageIconBackground(Color color) => FrozenBrush(Color.FromArgb(55, color.R, color.G, color.B));

    private async void LoadStorageBranding(IEnumerable<string> names)
    {
        if (_closing || StorageSettings.Visibility != Visibility.Visible) return;
        string[] pending = names.Where(name => _storageBrandingRequested.Add(name)).ToArray();
        if (pending.Length == 0) return;
        try
        {
            var found = await Task.Run(() => StorageBranding.Load(pending));
            if (_closing || found.Count == 0) return;
            foreach (var pair in found) _storageBranding[pair.Key] = pair.Value;
            _usageEntries = null;
            if (StorageSettings.Visibility == Visibility.Visible) ApplyStorageSnapshot();
        }
        catch (Exception error) { _telemetry.Event("storage-icon-error", new { error.Message }); }
    }

    private void OnStorageChartSelected(object sender, int index)
    { if (_usageSnapshot is not null && index >= 0 && index < _usageSnapshot.Buckets.Length) SelectUsageBucket(_usageSnapshot.Buckets[index]); }
    private void OnStorageBucketClick(object sender, RoutedEventArgs args)
    { if (sender is FrameworkElement { DataContext: StorageBucketItem item }) SelectUsageBucket(item.Bucket); }
    private void SelectUsageBucket(UsageBucket bucket) { _usageGame = bucket.Name; ShowStorageFiles(); }
    private void OnStorageAll(object sender, RoutedEventArgs args) { _usageGame = null; ShowStorageFiles(); }
    private void OnStorageSort(object sender, RoutedEventArgs args)
    {
        string sort = (string)((Button)sender).Tag;
        _usageAscending = sort == _usageSort ? !_usageAscending : sort == "file";
        _usageSort = sort; ShowStorageFiles();
    }

    private async void OnStorageDetailClick(object sender, RoutedEventArgs args)
    {
        if (sender is not FrameworkElement { DataContext: StorageDetailItem { FilePath: string path } }) return;
        try
        {
            if (_libraryIndex.FindByPath(path) is LibraryEntry entry)
                await OpenClipAsync(entry.Clip);
        }
        catch (Exception error) { StorageUsageMessage.Text = Localization.Text("Message.CouldNotOpenFile"); _telemetry.Event("storage-play-error", new { error.Message }); }
    }

    private void ShowStorageFiles()
    {
        if (_usageSnapshot is null) return;
        UsageBucket? selected = _usageSnapshot.Buckets.FirstOrDefault(bucket => string.Equals(bucket.Name, _usageGame, StringComparison.OrdinalIgnoreCase));
        StorageChart.Select(selected is null ? -1 : Array.IndexOf(_usageSnapshot.Buckets, selected));
        StorageAllButton.Background = (Brush)FindResource(selected is null ? "Hover" : "Surface");
        foreach (StorageBucketItem item in _usageBucketItems)
            item.IsSelected = string.Equals(item.Name, _usageGame, StringComparison.OrdinalIgnoreCase);
        UsageNode[] files = selected?.Node.Children ?? _usageSnapshot.Buckets.SelectMany(bucket => bucket.Node.Children).ToArray();
        StorageDetailsTitle.Text = selected?.Name ?? Localization.Text("Ui.AllReplays"); StorageDetailsTotal.Text = FormatBytes(files.Sum(file => file.Bytes));
        StorageDetailsPath.Text = "";
        StringComparer cultureComparer = StringComparer.Create(Localization.Culture, ignoreCase: true);
        IEnumerable<UsageNode> sorted = _usageSort switch
        {
            "file" => _usageAscending ? files.OrderBy(file => file.Name, cultureComparer) : files.OrderByDescending(file => file.Name, cultureComparer),
            "date" => _usageAscending ? files.OrderBy(file => file.Date) : files.OrderByDescending(file => file.Date),
            _ => _usageAscending ? files.OrderBy(file => file.Bytes) : files.OrderByDescending(file => file.Bytes)
        };
        foreach (Button header in StorageTableHeader.Children.OfType<Button>())
        {
            string label = (string)header.Tag switch { "file" => Localization.Text("Message.Name"), "date" => Localization.Text("Ui.Date"), _ => Localization.Text("Ui.Size") };
            header.ToolTip = Localization.Text("Message.SortBy") + label + ((string)header.Tag == _usageSort ? _usageAscending ? " ↑" : " ↓" : "");
            System.Windows.Automation.AutomationProperties.SetName(header, header.ToolTip.ToString());
            header.Foreground = (Brush)FindResource((string)header.Tag == _usageSort ? "Ink" : "Muted");
        }
        string iconPrefix = Localization.Text("Message.IconFor");
        StorageDetails.ItemsSource = sorted.Select(file =>
        {
            Color color = _usageSnapshot.Colors.GetValueOrDefault(file.Game, DefaultStorageColor);
            BitmapSource? brandIcon = _storageBranding.TryGetValue(file.Game, out var brand) ? brand.Icon : null;
            return new StorageDetailItem(
                file.Path,
                selected is null ? file.Game : file.Name,
                FormatClipDateTime(file.Date.ToLocalTime(), compact: false) + " · " + FormatBytes(file.Bytes),
                brandIcon,
                StorageIconBackground(color),
                FrozenBrush(color),
                iconPrefix + file.Game);
        }).ToArray();
        if (StorageDetails.IsLoaded && StorageDetails.Template?.FindName("PART_ScrollViewer", StorageDetails) is ScrollViewer scroller)
            scroller.ScrollToTop();
    }
}
