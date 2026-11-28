# Run this script in an elevated Windows PowerShell on the MySQL host.
# It creates a least-privilege account for the LabChat service and opens 3308.

$ErrorActionPreference = 'Stop'
$mysql = 'D:\cppsoft\mysql\bin\mysql.exe'
if (-not (Test-Path $mysql)) {
    throw "MySQL client was not found at $mysql"
}

function Read-PlainSecret([string] $Prompt) {
    $secure = Read-Host -Prompt $Prompt -AsSecureString
    $ptr = [Runtime.InteropServices.Marshal]::SecureStringToBSTR($secure)
    try {
        return [Runtime.InteropServices.Marshal]::PtrToStringBSTR($ptr)
    } finally {
        [Runtime.InteropServices.Marshal]::ZeroFreeBSTR($ptr)
    }
}

function Quote-MySql([string] $Value) {
    return $Value.Replace('\', '\\').Replace("'", "''")
}

$rootPassword = Read-PlainSecret 'MySQL root password'
$appPassword = Read-PlainSecret 'New labchat_app password'
if ([string]::IsNullOrWhiteSpace($appPassword)) {
    throw 'The application password must not be empty.'
}

$env:MYSQL_PWD = $rootPassword
$appPasswordSql = Quote-MySql $appPassword
$sql = @"
CREATE DATABASE IF NOT EXISTS labchat CHARACTER SET utf8mb4 COLLATE utf8mb4_unicode_ci;
CREATE USER IF NOT EXISTS 'labchat_app'@'%' IDENTIFIED BY '$appPasswordSql';
ALTER USER 'labchat_app'@'%' IDENTIFIED BY '$appPasswordSql';
GRANT ALL PRIVILEGES ON labchat.* TO 'labchat_app'@'%';
FLUSH PRIVILEGES;
SELECT User, Host FROM mysql.user WHERE User = 'labchat_app';
"@

& $mysql --protocol=TCP --host=127.0.0.1 --port=3308 --user=root --batch --execute=$sql
if ($LASTEXITCODE -ne 0) {
    throw "MySQL authorization failed with exit code $LASTEXITCODE"
}

New-NetFirewallRule -DisplayName 'LabChat MySQL 3308' -Direction Inbound \
    -Action Allow -Protocol TCP -LocalPort 3308 -Profile Any \
    -ErrorAction SilentlyContinue | Out-Null

Write-Host ''
Write-Host 'LabChat MySQL account is ready.' -ForegroundColor Green
Write-Host 'Set these variables in WSL before starting labchat:'
Write-Host "export LABCHAT_MYSQL_USER=labchat_app"
Write-Host "export LABCHAT_MYSQL_PASSWORD='<the New labchat_app password>'"
Remove-Item Env:\MYSQL_PWD -ErrorAction SilentlyContinue
