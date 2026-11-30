package dyn.example;

public class Native {
  static native int add(int a, int b);
  static native String greet(String name);

  public static void main(String[] args) {
    System.load(args[0]);
    System.out.println(add(2, 40));
    System.out.println(greet("Android"));
  }
}
