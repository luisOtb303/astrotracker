// PIPP, Version=1.0.0.0, Culture=neutral, PublicKeyToken=null
// PIPP_Application.Program
using System;
using System.Windows.Forms;
using PIPP_Application;

internal static class Program
{
	[STAThread]
	private static void Main()
	{
		Application.EnableVisualStyles();
		Application.SetCompatibleTextRenderingDefault(defaultValue: false);
		Application.Run(new Form1());
	}
}
