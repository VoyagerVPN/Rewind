using System.Windows;

namespace Rewind.Preview;

internal static class RewindThemeHelper
{
    private static readonly Uri ThemeUri = new("pack://application:,,,/Rewind;component/RewindTheme.xaml", UriKind.Absolute);

    public static void EnsureLoaded(Application? app)
    {
        if (app is null) return;
        foreach (ResourceDictionary existing in app.Resources.MergedDictionaries)
        {
            if (existing.Source is Uri source &&
                (source == ThemeUri || source.OriginalString.EndsWith("RewindTheme.xaml", StringComparison.OrdinalIgnoreCase)))
                return;
        }
        app.Resources.MergedDictionaries.Add(new ResourceDictionary { Source = ThemeUri });
    }
}
