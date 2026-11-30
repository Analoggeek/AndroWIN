package com.androwin.ui.theme

import android.os.Build
import androidx.compose.foundation.isSystemInDarkTheme
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.darkColorScheme
import androidx.compose.material3.dynamicDarkColorScheme
import androidx.compose.material3.dynamicLightColorScheme
import androidx.compose.material3.lightColorScheme
import androidx.compose.runtime.Composable
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.platform.LocalContext

// AndroWIN brand palette: deep slate surfaces with a boot-green accent
// (matches the launcher glyph). Used when dynamic color is unavailable.
private val DarkColors = darkColorScheme(
    primary = Color(0xFF3DDB84),
    onPrimary = Color(0xFF00391D),
    primaryContainer = Color(0xFF00522F),
    onPrimaryContainer = Color(0xFF5FF8A0),
    secondary = Color(0xFFB6CCB9),
    onSecondary = Color(0xFF20352A),
    background = Color(0xFF101418),
    onBackground = Color(0xFFE0E3E0),
    surface = Color(0xFF161B20),
    onSurface = Color(0xFFE0E3E0),
    surfaceVariant = Color(0xFF3F4943),
    onSurfaceVariant = Color(0xFFBFC9C2),
    error = Color(0xFFFFB4AB),
    onError = Color(0xFF690005)
)

private val LightColors = lightColorScheme(
    primary = Color(0xFF006D40),
    onPrimary = Color(0xFFFFFFFF),
    primaryContainer = Color(0xFF5FF8A0),
    onPrimaryContainer = Color(0xFF002112),
    secondary = Color(0xFF4E6355),
    onSecondary = Color(0xFFFFFFFF),
    background = Color(0xFFF6FBF4),
    onBackground = Color(0xFF181D1A),
    surface = Color(0xFFFFFFFF),
    onSurface = Color(0xFF181D1A),
    surfaceVariant = Color(0xFFDDE5DD),
    onSurfaceVariant = Color(0xFF3F4943),
    error = Color(0xFFBA1A1A),
    onError = Color(0xFFFFFFFF)
)

/**
 * AndroWIN app theme: system dark-mode aware, with Material You dynamic
 * color on Android 12+ and the brand palette as the fallback.
 */
@Composable
fun AndroWinTheme(
    darkTheme: Boolean = isSystemInDarkTheme(),
    content: @Composable () -> Unit
) {
    val colorScheme = when {
        Build.VERSION.SDK_INT >= Build.VERSION_CODES.S -> {
            val context = LocalContext.current
            if (darkTheme) dynamicDarkColorScheme(context) else dynamicLightColorScheme(context)
        }
        darkTheme -> DarkColors
        else -> LightColors
    }

    MaterialTheme(
        colorScheme = colorScheme,
        content = content
    )
}
